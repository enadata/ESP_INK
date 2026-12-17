# ESP_INK 电子书阅读器设计文档

| 字段 | 内容 |
| --- | --- |
| 文档编号 | DOC-DES-001 |
| 版本 | v1.2（ESP32-S3-WROOM-1-N8R2 基线；EPUB/图片/动态字体扩展） |
| 状态 | 目标设计；接口尚未在代码中实现 |
| 需求依据 | [requirements.md](requirements.md) |
| 接口契约 | [api/README.md](api/README.md) 及各分册 |

本文只说明“怎么实现、为什么这样拆”；功能定义和验收口径以需求文档为准，函数签名、错误码和所有权以 API 分册为准。文中 `FR-*`、`NFR-*` 均为需求 ID。

## 1. 范围与关键设计结论

目标是在 S3 模组上把现有驱动/demo 演进为支持 EPUB/TXT、书内文字与图片混排的离线电子书阅读器。核心结论：

1. **仍然保留 48,000 B 主画布的单缓冲所有权模型**，但把主画布固定在内部 SRAM，PSRAM 只放页面任务池（2×96 KiB，承载文字、字形和图片的 1-bit 副本）、页面缓存、动态字体引擎/字形缓存、EPUB/解压/图片解码与索引缓冲、书库元数据。S3 的 2 MB PSRAM 用来增加余量，不用来放宽“所有内存必须有界”的规则。
2. **四个长期任务**：`app`（状态/导航/绘制）、`display`（独占面板和刷新策略）、`reader`（打开/排版/翻页/索引）、`library`（扫描/进度/设置持久化）。默认把 app/display 绑在 core 0，reader/library 绑在 core 1；正确性不依赖绑核，队列和所有权才是同步边界。
3. **刷新模式仍由显示服务独占决策**：局部刷新必须先有“基线”；整屏 `FULL` 走 `prepare_full_refresh + load_base_map`，同时建立基线；`FAST` 会作废基线；首次覆盖层没有基线时由显示服务选择一次建立基线的全刷。现有驱动的内部 `write_partial_window()` 复位属于局部序列内部步骤。
4. **文档、字体、排版全部流式/按需**：不把整本书或完整 CJK 字体读入内存。阅读进度保存文档定位符，版式变化后锚定修改前第一个可见字符。
5. **S3 的 8 MB Flash 使用双 3 MB OTA 槽 + 1.625 MB LittleFS**；V1.0 不做 OTA 界面，但保留升级分区，应用镜像和资源不得写回 C3/4 MB 的旧布局。
6. **格式与图片**：设备端原生支持非 DRM 的 EPUB 2.0/3.x 可重排书与 TXT（UTF-8/GB18030）；PDF、MOBI、AZW3、FB2、HTML、Markdown 由 PC 端离线工具转为 EPUB 3。书内 JPEG/PNG/GIF（首帧）/BMP 块级图片按内容列宽等比适配、固定算法抖动成 1-bit，再与文字一起分页；流式解码，不把高分辨率源图整张转成 RGB 常驻。
7. **动态字体**：正文字体来自 SD `/sdcard/fonts` 的 `.ttf`/`.otf`，reader 服务在运行时建立字体目录（最多 16 个），按当前字号对所需字形按需读取表/轮廓并栅格化为 1-bit。固件不内嵌正文字体、不整份载入字体；设置里可在可用字体间实时切换/预览、取消或确认持久化（FR-FONT、FR-SET-003）。

## 2. 分层与模块边界

```text
┌──────────────────────────────── app task（core 0）────────────────────────────────┐
│ app：事件队列、状态机、路由、屏幕栈、休眠/唤醒恢复                                  │
│  ├─ ui：书库/阅读/菜单/设置/对话框；把屏幕数据画到画布                                │
│  ├─ gfx：480×800 逻辑坐标、1-bit 画布、1-bit 掩码贴图、脏矩形                        │
│  ├─ reader_service 客户端、library_service 客户端、display 客户端                     │
└───────┬──────────────────────────────┬────────────────────────────────┬──────────┘
        │ 请求/事件队列                 │ PRESENT/ Done                  │ 请求/事件队列
┌───────▼───────── reader task（core 1）┐ ┌────▼──── display task（core 0）┐ ┌▼──────── library task（core 1）┐
│ reader_service：会话、打开/翻页/重排   │ │ display service：刷新策略、状态  │ │ library_service：扫描、进度/设置  │
│  ├─ document：TXT/EPUB 适配器、XHTML 解析│ │  ├─ 窗口对齐/裁剪、scratch      │ │  ├─ NVS（设置）                 │
│  ├─ image：流式解码 + 缩放 + 1-bit 抖动  │ │  └─ 基线/刷新计数/重试          │ │  └─ LittleFS（进度双槽）         │
│  ├─ font/layout：字形、分页、页任务池/索引│ │    epd 驱动（独占调用）         │ │    storage/VFS 端口              │
│  └─ PSRAM：页面任务池/缓存/解码/索引缓冲 │ │    SPI2 总线管理器（BSP 持有）   │ │                                 │
└──────────────────────────────────────┘ └─────────────────────────────────┘ └─────────────────────────────────┘
                     公共平台层（BSP/平台端口）：SPI2 总线管理器、GPIO、输入、存储、电源、时钟
```

| 组件/目录（建议） | 职责 | 禁止事项 | API 分册 |
| --- | --- | --- | --- |
| `app/` | 启动、事件循环、状态机、路由/屏幕栈、服务生命周期、休眠恢复 | 解析文档、读 SD 大文件、直接调用面板驱动 | [app-ui.md](api/app-ui.md) |
| `ui/` + `gfx/` | view model、屏幕绘制、选中高亮、1-bit 画布、脏矩形 | 调显示策略/驱动；阻塞读文件 | [app-ui.md](api/app-ui.md)、[graphics.md](api/graphics.md) |
| `display/` | PRESENT、画布所有权、刷新模式/基线/计数、窗口对齐/裁剪、错误恢复 | 解析文档/理解页/书业务 | [display.md](api/display.md) |
| `reader/` | 阅读会话、TXT/EPUB 文档、图片解码/抖动、字体、排版分页、页任务池、页索引 | 操作画布/面板；修改 app 状态 | [reader.md](api/reader.md)、[document.md](api/document.md)、[image.md](api/image.md)、[font.md](api/font.md)、[layout.md](api/layout.md) |
| `library/` | 扫描书库、内容指纹、设置加载/保存、进度防抖与原子提交 | 绘制 UI；在 app 任务里扫描 SD | [library.md](api/library.md) |
| `platform/`、`bsp/` | SPI2 总线管理器、输入扫描、存储端口、唤醒/深睡、引脚配置 | 排版/刷新策略/阅读业务 | [platform.md](api/platform.md) |
| `epd_gdey0426t82/` | 现有面板时序/初始化/全刷/快刷/局部刷新/面板深睡 | 书库、刷新次数策略、格式解析 | 设计 §4.3 + 现有公共头文件 |

依赖只能从上向下：`app/ui → services → 算法模块 → platform ports`。`display` 不依赖文档/字体/图片/排版；`reader` 不依赖 `gfx/display`；`gfx` 不调用 `display`。纯算法模块（定位符运算、ZIP/OPF/XHTML/CSS 解析、图片解码/抖动、分页、layout_key、脏矩形、刷新状态机、进度序列化）只依赖标准 C 和公共错误类型 `esp_err_t`，不调用 FreeRTOS/驱动；主机测试提供最小兼容头，平台适配层负责错误映射。`components/*` 的公共头文件遵循 `api/README.md`。

## 3. S3 运行时与资源模型

### 3.1 任务、核心与队列

| 任务 | 默认核心/优先级（相对） | 拥有的资源 | 阻塞点/唤醒 |
| --- | --- | --- | --- |
| `app` | core 0 / 最高业务优先级 | 应用状态、屏幕栈、当前配置、画布（持令牌时） | `app` 事件队列、输入扫描节拍（每 20 ms）；不能被显示刷新阻塞 |
| `display` | core 0 / 高于 reader | `epd` 句柄、面板状态/基线/计数器、窗口 scratch、画布（持令牌时） | PRESENT 队列；驱动 BUSY 轮询在 `vTaskDelay` 中让出 CPU；空闲超时 |
| `reader` | core 1 / 普通 | 文档适配器、字体 provider、会话、page_job 池、索引构建状态 | 命令队列；后台索引切片；**不持有画布** |
| `library` | core 1 / 低于 reader | SD/LittleFS 扫描、设置/进度数据库、写队列 | 命令队列与持久化 I/O；**不持有画布/面板** |

- 使用 FreeRTOS SMP：默认 `app`/`display` 绑 core 0，`reader`/`library` 绑 core 1（`xTaskCreatePinnedToCore` 的配置集中在 app 初始化处，可配置）。单核降级/任意绑核不允许改变 API 语义；跨任务通信只走队列/不可变对象所有权转移。
- V1.0 不新增输入任务/NVS 任务/OTA 任务；输入由 app 每 20 ms 调 `input_scan()` 扫描，NVS 读在初始化阶段直接进行，NVS 写由 library 任务承担。
- **队列定长**。消息不带发送者栈指针；大对象（`page_job_t`、书库列表、窗口数据）通过各自对象池的所有权转移，接收方用完后归还。队列满返回 `ESP_ERR_READER_BUSY` 或应用合并请求，不无限排队。
- 每个异步请求带 `request_id` 和 `generation`。`app` 在切换书、关闭会话、改变版式时递增 generation；所有完成回调带回原值，旧值结果被丢弃并归还缓冲（FR-READ-007、NFR-REL-003）。
- 回调均在自己的服务任务里执行，不能在回调里再次调用同一服务的阻塞接口或调用 `*_destroy()`；回调只把事件投递到 app 队列（可用非阻塞发送失败返回/重试，不无限阻塞）。

### 3.2 S3 模组与 Flash 分区

基线模组：`ESP32-S3-WROOM-1-N8R2`（8 MB Flash、2 MB quad PSRAM、模块内置 PCB 天线）。启动后 `CONFIG_SPIRAM=y`，PSRAM 在 app 进入主循环之前完成初始化；不能在 PSRAM 初始化前分配其中的池。`esp_psram_get_size()` 与初始化结果需要在启动日志中记录；若检测不到 2 MB PSRAM，应用进入“不可用”错误页而不是假装分配成功。

8 MB Flash 分区（示意，落实时用实际 `idf.py size` 和 `esp_littlefs` 配置复核；app 镜像必须小于槽位并留出余量）：

```csv
# Name,   Type, SubType,  Offset,   Size,     Flags
nvs,      data, nvs,      0x9000,   0x6000,
phy_init, data, phy,      0xf000,   0x1000,
otadata,  data, ota,      0x10000,  0x2000,
ota_0,    app,  ota_0,    0x20000,  0x300000,
ota_1,    app,  ota_1,    0x320000, 0x300000,
storage,  data, littlefs, 0x620000, 0x1a0000,
coredump, data, coredump, 0x7c0000, 0x40000,
```

- `ota_0/ota_1` 各 3 MiB，`storage` 1.625 MiB，`coredump` 256 KiB；`storage` 用于进度双槽、索引缓存、小型书库缓存等可重建数据。书与 `.ttf`/`.otf` 字体文件在 SD 卡，不进内部 flash。
- V1.0 可以继续从串口烧录，不交付 OTA UI；但后续 OTA 直接使用预留槽位，不需要重新分区。`app` 镜像和 `coredump` 的处理不得依赖 C3 4 MB 布局。
- 内部 LittleFS/ NVS 挂载失败属于 boot 错误路径（FR-BOOT-004）；SD 卡挂载失败是非致命状态，书库显示空态/错误态，可稍后重试。

### 3.3 SRAM/PSRAM 分级与预算

S3 的 512 KB 内部 SRAM 不与 PSRAM 等价：主画布、ISR/DMA/总线相关缓冲、热路径和高频字形工作池放内部 SRAM；大容量、访问相对稀疏的页面任务/页面缓存/索引放 PSRAM。**不得**把任务栈、窗口 scratch、主画布或显示帧缓冲放到 PSRAM。

#### 内部 SRAM：阅读器自用预算 ≤160 KiB

| 项目 | 预算 | 所有者/说明 |
| --- | ---: | --- |
| 主画布（原生 800×480×1bpp） | 48,000 B | `gfx`；唯一整屏画布，静态/初始化时一次分配 |
| 窗口 scratch（局部窗口打包） | 8,000 B | `display`；单窗口高度受此限制，超高窗口拆窗 |
| 热字形/行缓存 | 16,000 B | reader；有界 LRU/行预取 |
| 文档流式解码/热缓冲 | 8,000 B | reader；至少 512 B 块缓冲 + UTF-8 状态/小索引 |
| app 状态、服务句柄、队列/对象池头 | 16,000 B | app + 各任务常量队列；消息尽量小且定长 |
| 4 个任务栈 + TCB/保护 | 28,000 B | app≈8 KiB、display≈6 KiB、reader≈8 KiB、library≈4 KiB；以 high-water 校准 |
| **合计** | **约 124,000 B（121 KiB；≤160 KiB）** | 约 36 KiB 留给对齐/调试/后续确定性优化；溢出必须先改设计 |

#### PSRAM：阅读器自用预算 ≤1.75 MiB

| 池 | 预算 | 回收/说明 |
| --- | ---: | --- |
| 渲染页 LRU 缓存 | 96,000 B | 2 页 × 48,000 B；可选优化，淘汰最久未用页；缺失就从文本/字形/图片重新排版 |
| `page_job` 双槽池 | 196,608 B | 2 × 96 KiB；每槽含定位符、字形表、放置表、字形位图与 1-bit 图片位图；用尽返回受控错误或按带/移动图片处理 |
| 动态字体引擎池 | 393,216 B | reader/font（384 KiB）；face/stream、字体表窗口、glyph slot、栅格工作区；自定义分配器全部来自此固定池 |
| 已栅格化字形缓存 | 262,144 B | reader/font（256 KiB）；按 `face_id+font_version+像素字号+码点+FONT_RENDER_VERSION` 的 LRU，淘汰不影响结果 |
| EPUB/图片/文档/索引缓冲 | 786,432 B | reader（768 KiB）；包括 ZIP/inflate 状态、XHTML/CSS 解析窗口、图片解码行/表/抖动缓冲、页索引数组与后台索引工作区 |
| 书库元数据与快照缓冲 | 65,536 B | library；固定书数/标题上限，超限按设计返回错误并提示，不动态扩容 |
| 余量 | 35,072 B | 对齐、对象头、合并/未来确认过的微调；任何新增池必须显式登记 |
| **合计上限** | **1.75 MiB（1,835,008 B）** | 2 MB PSRAM 其余 256 KiB 留给 IDF 系统；V1.0 不启用 Wi-Fi，仍须在 M1 实测系统 PSRAM 占用 |

- 池在启动时一次性分配（`heap_caps_malloc(..., MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)` / 内部 SRAM 的相应 cap），分配失败返回 `ESP_ERR_NO_MEM`；稳定运行的热路径不做通用 `malloc/free`。每个池的持有者和释放路径在 API 文档和单元测试中明确。
- `page_job` 槽大小（96 KiB）按 4 档字号、最大字形字节数和单张整页图片（内容框 448×728 像素时 1-bit 位图约 40,768 B）的静态分析确认；单页超过 96 KiB 时 reader 服务按块/图片移页、按行带拆分（把同一页多次 blit）或返回 `ESP_ERR_NO_MEM` 并让 UI 提示，不能悄悄扩大池。V1.0 验收夹具必须不触发非预期的池溢出。字体栅格引擎不得使用通用堆分配绕过上述字体池；若 OQ-11 选型的真实需求超过 384 KiB，必须走预算变更评审（不能直接增大总 PSRAM 上限）。
- PSRAM 中的内容在 MCU 深睡后视为丢失；唤醒后按需重建。页面缓存和索引是可丢弃加速物，不参与进度正确性。

## 4. 功能设计

### 4.1 启动、事件循环与屏幕导航（FR-BOOT、FR-UI、FR-INPUT）

**启动顺序**（由 `app_run()` 固定编排，`main/main.c` 只调用它）：

1. 初始化 NVS、基础平台和日志；调用 `bsp_init()` 建立 SPI2 总线、面板/按键 GPIO、电源保持和唤醒配置。
2. `storage_init()`：挂载内部 LittleFS/NVS；尝试挂载 SD，失败只记录状态和错误码，不阻止启动。
3. `power_init()`：读取唤醒原因（冷启动/按键深睡唤醒），配置需要由软件参与的唤醒源；`input_init()` 配置按键 GPIO。
4. 读取设置默认值/校验结果；调用 `doc_manager_init()` 注册内置 TXT/EPUB 适配器；创建 `gfx_canvas`（内部 SRAM 一次性分配）；创建 `display_service`（内部初始化 EPD 并接管句柄）。
5. 创建 `library_service`、`reader_service`（各自启动任务、创建队列和 PSRAM 池；必须晚于 `doc_manager_init()`，因为 library 扫描会用临时 `doc_reader` 读取 EPUB 元数据）。
6. app 异步发起 `reader_service_scan_fonts()`（字体目录）与 `library_service_scan()`（书库）；两个结果到达前不阻塞启动。设置里保存的字体 ID 不在新字体目录中时，打开书时由 app 按 FR-FONT-003 决定回退/提示。
7. 根据唤醒原因决定初始页面：冷启动 → 书库（先显示缓存/加载态并发起扫描）；深睡唤醒且 RTC 恢复记录有效 → 恢复书库或阅读页；无效/恢复失败 → 书库并提示。最后进入事件循环。

**app 事件循环**：

- app 负责任务创建/销毁顺序、服务客户端句柄和所有应用级状态。一个事件队列按类型处理：输入动作、显示完成、reader 事件、library 事件、内部定时器（20 ms 输入扫描、1 s 进度防抖等）。
- UI 只把“状态 + 数据”画到当前画布，返回导航效果；实际的打开书、请求翻页、应用设置、保存进度由 app 调服务 API。屏幕不直接调用 reader/library/display 服务，便于测试和避免跨任务回调重入 app 状态。屏幕契约与动作枚举见 [app-ui.md](api/app-ui.md)。
- 屏幕栈固定容量（例如 8 层）且每次 push/pop 都产生新的渲染请求。渲染顺序：`gfx_damage_clear` → 清背景/绘制全部可见层 → 页脚/弹窗 → 标脏或整屏；页面内容的 `page_job` 由 reader 以不可变所有权交给 app，app 通过 `page_job_visit()` 把字形掩码 blit 到画布，然后调用 `page_job_release()`。
- 状态机至少覆盖：`BOOTING / LIBRARY / READER / SETTINGS / SYSTEM_SLEEP_PREP / ERROR`。弹窗是覆盖层（不一定要独立状态），但阻塞性错误必须能被 BACK/CONFIRM 明确关闭。
- **输入**：app 每 20 ms 调 `input_scan()`，BSP 做 30–50 ms 去抖并报告按下/松开沿。app 只消费按下沿；V1.0 输入层不做长按/自动连发。输入队列、reader 请求和绘制请求都带 generation；连续 NEXT/PREV 可以合并为新的目标页，CONFIRM/BACK 等动作不丢。

**错误与中止**：打开失败/重排失败/显示超时/存储错误都发结构化的 app 事件；错误弹窗至少给出“返回书库/重试”中的安全动作。迟到的异步结果由 generation 丢弃，不能把旧页显示到新会话。

### 4.2 平台适配：总线、输入、存储、电源（FR-INPUT、NFR-MEM、FR-PWR）

- **SPI2 总线管理器**：S3 上 EPD 与 microSD 共用 SPI2（FSPI）。BSP 的 `bsp_init()` 初始化一次 SPI 总线并持有一个互斥量；EPD 驱动和 SD 适配层分别通过 `bsp_spi_bus_add_device()` 获取设备句柄，在命令/数据块序列外通过 `bsp_spi_bus_lock()/unlock()` 串行化。**BUSY 轮询期间不得持锁**。现有 `epd_bus_init()` 自己初始化/释放 SPI2 的行为在移植时拆掉，改为使用 BSP 总线句柄；现有 `epd_gdey0426t82_*` 调用序列不变（NFR-COMPAT-001）。
- **引脚**：S3 不复用 C3 的默认 GPIO（原 6/7/3/4/5/10 等）；全部在 BSP/Kconfig 配置。EPD 需要 SCLK/MOSI/CS/DC/RST/BUSY，SD 需要 SCLK/MOSI/MISO/CS，输入至少 4 个键（若用于 MCU 深睡唤醒，必须是芯片支持唤醒的 RTC GPIO，见 OQ-02）。默认值在硬件原理图确认后填入 Kconfig，不写死在驱动里。
- **输入**：`input_scan()` 由 app 任务每 20 ms 调用；BSP 记录原始电平、时间戳、去抖状态，并产生 `input_event_t`。不在中断中做业务，不依赖额外输入任务。唤醒键的原始电平在 `power_init()` 完成后仍可被首次扫描读取。
- **存储**：`storage_init()` 挂载内部文件系统并尝试 SD；固定逻辑路径：书 `/sdcard/books/`、字体文件 `/sdcard/fonts/`、内部 cache `/littlefs/reader/`。NVS 由设置服务使用。所有路径使用 POSIX 风格 VFS 路径，SD 缺失时 `/sdcard` 下操作返回 `ESP_ERR_READER_IO`/`ESP_ERR_NOT_FOUND`，不 panic。
- **电源**：见 §4.8；平台只负责“配置唤醒源/进入 MCU 深睡/读取唤醒原因”，不代替显示服务发面板深睡命令。

### 4.3 显示子系统（FR-DISP、FR-PWR、NFR-PERF）

#### 4.3.1 画布、坐标系和像素格式

- **逻辑画布**：480 宽 × 800 高，原点左上，矩形半开 `[x0,x1) × [y0,y1)`；`gfx` 只接受逻辑坐标。
- **原生帧缓冲**：`epd_gdey0426t82_write_partial_window()` 的校验为 `x < HEIGHT(800)`、`y < WIDTH(480)`、宽度为 8 的倍数；推断原生帧为 800 列 × 480 行、每行 100 B、共 48,000 B（位序/旋转方向必须在 M0 用非对称图案上屏确认）。`gfx` 内部用唯一固定映射把逻辑坐标变成原生帧像素，其他模块不直接解释原生坐标。
- 原生帧 `1=白、0=黑`（与驱动一致）；字形/位图掩码 `1=墨、0=背景`，`gfx_blit_mask()` 按 `ink_color` 写入画布。位图按行存、MSB 在左、行字节对齐。
- 逻辑画布只有一块（主画布）。`gfx` 同时维护一组脏矩形（上限如 16 个；合并/裁剪在逻辑坐标中进行）。`gfx_damage_take()` 由显示任务在持令牌时取出；溢出/全屏标脏会把“整屏”标志置位，策略退化为整屏更新。
- 逻辑→原生映射在 M0 用非对称图案锁定：横竖线、四个角标记、单像素棋盘；映射函数和 8 像素对齐规则成为共享单元测试，未确认前其他模块不能依赖坐标系（NFR-TEST-001）。

#### 4.3.2 所有权与 PRESENT 流程

画布所有权只有两个状态：`APP` 或 `DISPLAY`。没有像素锁，也不存在两个写者。

1. `app` 在持有画布时清空脏区、绘制完整目标状态，调用 `display_present(ds, canvas, hint, sequence)`。成功返回后画布归 display 任务，**app 只能继续收键/更新状态，不能调用任何 `gfx_*` 写操作**。
2. display 任务取出脏矩形，转换为原生坐标：先按 x 边界向下/向上扩大到 8 的倍数并扩大宽度到 8 的倍数，再裁剪到 800×480；丢弃空区域。若整屏标志、脏区过多、总面积超过阈值或 hint 要求，则走整屏模式。
3. 局部模式下，display 任务逐窗口把原生帧按行打包到 8,000 B scratch，再调用 `epd_gdey0426t82_write_partial_window()`；所有窗口写完后只调用一次 `refresh_partial()`。scratch 在每次驱动调用返回后可复用，但局部序列完成前不能被别的窗口写者覆盖。
4. 无论成功、超时还是异常，display 任务最终调用一次 `DISPLAY_DONE` 回调归还画布（`status`、`mode_used`、`sequence`）。若 `display_present()` 立即返回错误，画布仍属于调用者且不会有回调。
5. `app` 在 `render_pending` 时用最新状态重画（连续 NEXT 只保留最后目标），然后再次 PRESENT。这样慢刷新期间输入不丢，内存里始终只有一块整屏画布。

#### 4.3.3 刷新模式与基线状态机

显示服务只向应用暴露意图 `hint`（`CONTENT` / `OVERLAY` / `FORCE_CLEAN`），实际模式由策略选择并记录在完成事件中。

| 语义 | 现有驱动调用序列（显示任务内） | 作用 | 对基线影响 |
| --- | --- | --- | --- |
| `FULL`（带基线） | `prepare_full_refresh(h)` → `load_base_map(h, native_frame)` | 开机/唤醒首屏、残影清理、超预算升级、为首次覆盖层建立基线 | 把同一帧写入 0x24/0x26 并做全刷；成功后 `BASELINE_READY` |
| `FAST` | `prepare_fast_refresh(h)` → `display_fast(h, native_frame)` | 常规翻页的整屏快速更新 | 只走全屏快刷路径，基线作废为 `NO_BASELINE` |
| `PARTIAL` | 基线有效时逐窗口 `write_partial_window(h, native_rect, window_data)` → `refresh_partial(h)` | 菜单/选中项/对话框等覆盖层；关闭覆盖层写回原像素 | 基线保持有效，`partial_count++`；超预算后下一次走 `FULL` |

状态机（必须在显示服务内实现并单元测试）：

```text
UNINIT ──create/init──> NO_BASELINE（force_full_next = true）
NO_BASELINE ──FULL(load_base_map)──> BASELINE_READY
BASELINE_READY ──FAST──> NO_BASELINE
BASELINE_READY ──PARTIAL（count < budget）──> BASELINE_READY
BASELINE_READY ──PARTIAL 预算耗尽/强制清理/出错──> FULL(load_base_map) ──> BASELINE_READY
任一已初始化状态 ──enter_panel_sleep──> ASLEEP（基线作废，force_full_next = true）
ASLEEP ──下一次 PRESENT（显示服务内重新 prepare_full）──> NO_BASELINE → 先 FULL
任一状态 ──BUSY 超时/驱动错误──> FAULT；归还画布并通知错误；下一次 PRESENT 强制 FULL
```

基线语义的边界：

- `BASELINE_READY` 仅表示当前驱动序列允许继续局部窗口，不等价于“0x26 永远等于当前屏幕像素”。关闭覆盖层要把该区域的原始像素写回 0x24 再局部刷新；不能假设控制器自动同步 0x26。
- 当前驱动每次 `write_partial_window()` 都会复位面板；这是同一局部序列的组成部分，demo 已验证其可连续写多个窗口后一次 `refresh_partial()`。该内部复位不得被误判成“必须重新 load_base_map”，但局部序列中间也不能插入全刷准备、快刷、深度休眠或其他面板操作。
- `load_base_map()` 本身执行一次整屏全刷，因此“建立基线”不是免费的；显示服务的策略把 `FULL` 统一实现为 `load_base_map`（比 `display_full` 多写一遍 0x26，换取基线），并让局部覆盖层的首次进入由一次全刷建立基线、后续移动走局部刷新。M0 必须验证该序列与 `display_full` 的画面等价；若不成立，先修订设计和 API（例如 FULL 改用 `display_full` 并同步调整 OVERLAY 策略）再实现，不在代码里悄悄走另一套规则。
- 调用 `prepare_full_refresh()`/`prepare_fast_refresh()` 开始新的非局部刷新序列、面板深睡、重新初始化或故障恢复时，旧基线一律作废；只有本序列的 `FULL(load_base_map)` 成功后才重新进入 `BASELINE_READY`。

#### 4.3.4 刷新策略

策略是纯状态函数，输入为 `hint`、状态机状态、`fast_count`/`partial_count`、预算配置和 `force_full_next`；输出为 `FULL/FAST/PARTIAL`（以及返回时的计数更新、是否进入休眠）。默认规则：

1. `force_full_next`（创建/唤醒/故障后）或 `hint == FORCE_CLEAN` → `FULL`，成功后清空 `fast_count`/`partial_count`、`force_full_next=false`，基线 READY。
2. `hint == CONTENT`：始终按整屏全帧更新。`fast_count >= fast_budget` → `FULL`；否则 `FAST`（脏区覆盖整屏是正常情况，不因此强制全刷）。`FAST` 成功后 `fast_count++`、基线 NO_BASELINE、`partial_count=0`（新全屏内容不再沿用旧局部基准）。
3. `hint == OVERLAY`：基线 READY 且 `partial_count < partial_budget` → `PARTIAL`；否则 → `FULL`（如脏区已覆盖整屏或没有基线，做一次建立基线的全刷，随后可连续局部）；`FULL` 成功后计数清零、基线 READY。
4. 空闲超时（`idle_sleep_ms`，可配置，0 表示禁用自动面板休眠）：队列空时发 `enter_deep_sleep`，状态 ASLEEP，`force_full_next=true`、基线作废。下一次 PRESENT 由显示服务自动准备并做 `FULL`。
5. 每次 `FULL` 后重置计数；计数/预算属于显示服务私有状态，不在文档/UI 里重复实现。

`fast_budget`、`partial_budget`、`idle_sleep_ms` 的默认值由 M0 上屏/残影/功耗实验填入配置（OQ-06），文档不假设它们；策略必须对 0 或非法配置做参数校验并返回错误。`partial_count` 预算耗尽时下一个 OVERLAY 走 `FULL`，而不是把第 N+1 个局部刷新画出去。

#### 4.3.5 错误恢复、窗口约束与休眠

- 窗口约束：原生 x 必须 8 像素对齐，宽度为 8 的非零倍数，y/高度为正，窗口在 800×480 内；显示服务在提交驱动前再次校验，不满足就退化为整屏（`CONTENT` 按预算选 FAST/FULL，`OVERLAY` 选 FULL）。不能依赖驱动的 `x -= x%8` 静默把窗口左移。
- 显示任务捕捉驱动错误/`ESP_ERR_TIMEOUT`（BUSY 超时，默认 30 s，随 `epd` 配置）；对同一 PRESENT 最多“重新初始化 + 强制 FULL”一次，仍失败则状态置 FAULT、记录日志、归还画布并回调错误。下一次应用 PRESENT 以 `force_full_next=true` 重试；不无限重试、不吞掉错误。
- 系统休眠时显示任务必须先结束当前 PRESENT 并把画布归还；`app` 等回调后再保存进度，调用 `display_enter_panel_sleep()` 确认面板已睡，才让平台进入 MCU 深睡。面板已按空闲超时睡着时该调用幂等返回 OK（FR-PWR-001）。
- 测试注入：显示服务的驱动调用通过薄函数表/链接替换 fake；fake 记录模式、窗口、计数和顺序，用于主机测试策略与 AC-04/05；真机 M0 覆核坐标映射、`load_base_map` 序列、多窗口局部、休眠唤醒和 BUSY 超时（§7）。

### 4.4 文档与格式子系统（FR-DOC）

- **实例和注册**：`doc_reader_t` 是同步流式读取器，持有 `doc_source_t` 和 `doc_format_ops_t`；每个实例只属于一个任务，不跨任务共享。`doc_manager_init()` 在创建服务任务前调用，注册内置的 `doc_txt` 和 `doc_epub`；注册表此后只读，最多 4 个静态适配器。reader 任务负责正常阅读；library 任务在扫描时可以创建自己的 `doc_reader` 读取 EPUB 元数据（实例不共享）。
- **文档源**：`doc_source_from_storage_file()` 包装 `storage_file_t` 并接管其所有权；提供 `read_at(offset, buf, len, out_read)`、`get_size()`、`close()`。短读/EOF/错误严格区分：读到的字节数放 `out_read`，I/O 失败映射 `ESP_ERR_READER_IO`。
- **规范块**：`doc_block_t.kind` 为 `TEXT`、`HEADING`、`BREAK`（强制换页）或 `IMAGE`。TEXT/HEADING 可因 `text_cap` 限制拆成多个分块，用 `FIRST/LAST` 标出逻辑块边界，不截断 UTF-8 字符；BREAK 的 `text_len=0`；IMAGE 是单一完整块，`blob` 指向二进制资源、`text` 携带 alt 文本（可为空）、`image_width_hint/image_height_hint` 仅作提示且不得用于分配内存。`heading_level` 对 `h1`–`h6` 为 1..6，TEXT 为 0；V1.0 的 `style_flags` 为 0（强调样式留给 P1，不改块边界）。空行/被 CSS 隐藏的节点不产出块。
- **定位符**（`doc_locator_t`）：`resource_id` 标识文本资源，`block_offset` 是块起点在该资源中的字节偏移，`text_offset` 是块内 UTF-8 字节偏移（必须在码点边界）。TXT 的 `resource_id=0`，`block_offset` 为去掉 BOM 后的行首字节偏移，`text_offset` 是行内容内偏移；EPUB 的 `resource_id` 是 spine 内序号（从 0 开始），`block_offset` 是当前 XHTML 文档解压后字节流中的块起始偏移，`text_offset` 是该块提取文本内的 UTF-8 字节偏移（IMAGE 为 0）。`seek()` 对 TXT 直接定位到行/行内位置；对 EPUB 定位到对应 spine 文档并流式重解析到 `block_offset`。定位符在和 `content_version`、文档映射规则版本匹配时稳定；排版器不解释内部语义。
- **图片与二进制资源**：`doc_blob_ref_t { resource_id, reserved, offset, length }` 是适配器私有的资源引用；IMAGE 块的 `blob` 指向它。`doc_reader_open_blob()` 返回只读字节流（EPUB 条目解压后的原始图片字节；未来 FB2 可为 base64 解码后的字节），`doc_blob_read()` 只向前流式读取、EOF 用 `out_read=0` 表示，`doc_blob_close()` 关闭。blob 与阅读游标无关，可以在阅读过程中打开；blob 未关闭前不得 `doc_reader_close()`。所有 blob 读取仍只由 reader 任务执行。
- **TXT 解码规则**：开头有 UTF-8 BOM 时按 UTF-8；UTF-16/UTF-32 BOM 的 TXT 报编码错误。无 BOM 时在打开阶段只读取**有界前缀**（常量 `DOC_TXT_PROBE_BYTES`，初值 64 KiB，按实测调整）做严格 UTF-8 校验：通过则锁定 UTF-8，遇非法序列则锁定 GB18030/GBK；纯 ASCII 前缀视为 UTF-8（与 GB18030 ASCII 兼容）。之后整本按锁定编码流式解码，出现无法解码的序列/字符中间截断返回 `ESP_ERR_READER_ENCODING`，不再中途切换编码（避免前页与后页矛盾、也不为探测预读整本大书）。CRLF/CR→LF；每个非空行是一个段落块，超长行按 UTF-8 码点边界分块；IMAGE/BREAK 不由 TXT 产出。
- **EPUB 适配器（`doc_epub`）**：内置流式只读 ZIP 子集（`stored`/`deflate`；解析 EOCD/中央目录；不写临时文件、不整本解压）→ `META-INF/container.xml` → OPF（标题、作者、语言、manifest、spine）。遇到 ZIP 加密标志、加密条目或 `META-INF/encryption.xml` 声明加密 → `ESP_ERR_READER_DRM`；缺少 container/OPF、坏 CRC/非法压缩、越界偏移、过多条目/路径/单条目超限、spine 指向不存在资源 → `ESP_ERR_READER_FORMAT`/`ESP_ERR_READER_IO`。压缩流由固定 PSRAM 缓冲驱动，读多少解压多少；条目数量、路径长度、XHTML 大小、压缩比等常量上限放在 `doc_epub.h` 并单测。
- **EPUB XHTML 映射**：流式 XML/XHTML tokenizer（不开 DOM、不解析外部实体/DTD）：`p/div`、`blockquote`、`li` 等转 TEXT 块，`h1`–`h6` 转 HEADING，`br` 在 TEXT 文本中写入 `'\n'` 表示段内换行，`hr` 或强制换页 CSS 转 BREAK（强制换页），`img` 转 IMAGE；未知标签透明展开，`head/script/style/noscript` 不进入正文。属性/实体按 XML 规则解码；图片 `src` 仅在 EPUB 容器内按相对路径解析到 manifest 资源，外部 URL、`data:` 或缺失资源不联网，交给图片管线以占位/alt 降级。容器路径规范化并拒绝 `..`/绝对路径越界；不执行脚本、不跟随阅读超链接（目录/链接跳转属于后续）。
- **EPUB 基础 CSS**：一个小型、流式的样式匹配器解析 XHTML 内联 `style` 与容器内 `<style>`/引用 CSS 中的简单选择器（标签、`.class`、`#id`，后者覆盖前者、内联优先），只让 `display:none` 与强制换页（`page-break-before/after: always` 等）影响 P0 输出；其余属性被安全忽略并保留正文。`:hover` 等动态伪类/未知 at-rule/外部 URL 忽略；`display:none` 的子树不产出块。基础对齐、缩进、粗斜体等可 P1 用保留的 `style_flags`/更多字段扩展，不改变本节的块和定位符不变量。
- **元数据**：`doc_reader_get_metadata()` 返回格式 id、标题、作者、语言；TXT 提供空元数据（书库用 basename 回退），EPUB 从 OPF 读取并截断到定义上限。书库扫描在 library 任务里用临时 `doc_reader` 取元数据（失败标记 `readable=false`），不持有 reader 服务的句柄。
- **PC 导入转换工具（不在固件内）**：`tools/ebook_import/` 接收 DRM-free 的 PDF、MOBI、AZW3、FB2、HTML、Markdown，调用经过选型/许可证确认的开源转换器或库（如 Calibre `ebook-convert`、Pandoc、PyMuPDF 等）生成标准 EPUB 3；工具只做离线包装、参数归一、DRM/加密检测与报告生成，不绕过 DRM，不进入设备镜像，不增加设备端格式分支。输出 EPUB 使用与原生书相同的夹具验收（可重排文字、块级图片、基础结构/样式）；对固定版式、扫描 PDF、损坏图片在报告中说明跳过原因。格式检测、解析全部留在 `doc_epub`，UI/显示/书库只认 `doc_reader_t`。
- 文档层不包含 `gfx`、`display`、`FreeRTOS` 或字体头；所有缓冲由 reader/library 工作上下文提供，错误统一按 [api/README.md](api/README.md) 的错误码返回。新增格式仍通过 `doc_format_ops_t` 注册，不在 UI/显示服务内写格式分支。

### 4.5 动态字体子系统（FR-FONT、FR-SET-001–003）

- **来源与边界**：正文字体是用户放在 `/sdcard/fonts` 的 `.ttf`/`.otf` 静态单字体文件，由设备端字体引擎在运行时打开、读取表/轮廓并按当前字号栅格化；**固件不内嵌正文字体**，也不把完整字体文件/全部字形载入 RAM 或复制到内部 flash。V1.0 不支持 TTC 集合、可变字体、彩色字体（COLR/SVG-in-OTF 等）、彩色 emoji 字体和网络字体：扫描时跳过并记录，不能影响其它字体。
- **字体目录（`font_catalog`）**：reader 服务持有自己的只读字体目录实例；`font_catalog_scan(font_dir)` 遍历 `.ttf`/`.otf`（跳过隐藏/临时/坏文件），通过字体引擎读取 SFNT 目录/名称表/基本度量验证字体，提取显示名（OpenType name 表 family/style，失败用去扩展名 basename 的 UTF-8）并生成描述 `{face_id, font_version, display_name, path}`。`font_version` 为文件大小+头/中/尾采样的内容指纹；`face_id` 由 `font_version` 与规范化 family/style 生成的 32 位稳定 ID（非安全用途）。同一内容移动路径/重启后 ID 稳定；重复 ID 去重；按显示名再路径稳定排序，最多 **16** 个有效字体。目录扫描完成/刷新时产生 `READER_EVENT_FONT_LIST`（描述符只在回调期间有效，app 复制）。
- **动态加载与栅格引擎**：`font_face_open(provider, descriptor, pixel_size, &face)` 只绑定字体来源与该字号，不生成全字形表；实现选用可流式随机访问的开源 TTF/OTF 栅格引擎（候选为裁剪后的 FreeType，最终由 OQ-11 冻结许可证/体积/内存可行性）。字体表经自定义流回调走 `storage` 的随机读，不为读字体把整份文件复制到 RAM；自定义内存分配器只从 PSRAM 的 **384 KiB 字体引擎池**取内存，所有失败返回 `ESP_ERR_NO_MEM`，不调用通用无界堆。`FONT_RENDER_VERSION=1` 固定 hinting 策略、字距取整与“8-bit 灰度覆盖率→1-bit（阈值）”规则，并进入 `layout_key`。
- **按需字形路径**：`font_provider_get_glyph(provider, face, codepoint, bitmap_buf, bitmap_cap, &glyph)` 执行 cmap 映射→取轮廓→在 `face` 绑定的像素字号下栅格化→亮度/覆盖率阈值二值化为 1-bit mask→写入调用者 `page_job` 缓冲区并返回 bearing/advance/stride。输出 `1=墨、0=背景`、MSB 在左、行字节对齐；位图不引用 provider 内部缓存。face 没有该码点时返回 `ESP_ERR_NOT_FOUND`，由 layout 走回退链；同一字体、字号、`FONT_RENDER_VERSION` 的字形结果必须确定。
- **回退链**：当前正文字体（动态 `face`）→ **同字号的**内置回退字形（编译进应用，覆盖全部 UI 文案、ASCII/数字/常用标点）→ 固定宽度的缺字占位符。内置回退只服务界面与缺字兜底，不能替代完整 CJK 正文字体；空字体目录时 UI 仍可用，但打开书返回 `ESP_ERR_READER_NO_FONT`。全部缺失时使用字体面的 `missing_advance`，保证行宽/分页稳定（FR-FONT-002）。
- **缓存与内存**：PSRAM 384 KiB 字体引擎池（face/stream、表窗口、glyph slot、栅格工作区）+ 256 KiB 已栅格化 1-bit 字形缓存（LRU，键含 `face_id + font_version + pixel_size + codepoint + FONT_RENDER_VERSION`）+ 内部 SRAM 16 KiB 热索引/小字形缓存；绝不按整页唯一字形数、整本书或整个 CJK 字体增长。缓存未命中时按需读 SD/栅格；命中只影响速度，不改变度量/位图结果。`page_job` 只保存本页需要的字形副本（与图片共享 96 KiB 槽；`font_provider_get_glyph` 不做与页任务容量无关的分配）。
- **目录刷新与失效**：启动/进入设置/刷新 SD 后 app 发 `reader_service_scan_fonts()`，目录更新只接受完整扫描结果。当前 chosen face 的文件内容变化（`font_version` 或 `face_id` 改变）使新 `layout_key`/索引缓存失效；当前页正在显示的 job 和已保存的定位符仍有效。已选 `font_face_id` 不在新目录时：切换请求返回 `ESP_ERR_READER_NO_FONT` 并保持旧页/旧设置；app 在下次打开/或收到目录时按 FR-FONT-003 决定回退到首个有效字体（`font_face_id=0` 自动）并提示，不能选择不存在的字体。`font_face_id=0` 表示自动选择目录中第一个有效字体。
- **实时字体调整（FR-SET-003）**：设置屏幕的“字体”项按 `READER_EVENT_FONT_LIST` 的显示名循环（PREV/NEXT），每次选择变化都调用 `reader_service_apply_settings()`（app 合并连续按键到最新选择，单在途时等待前一个 `PAGE_READY`），当前页原地以新字体/字号/行距/边距重排并重新栅格化（不重启、不重开书），返回 `PAGE_READY` 后 app 合成并 PRESENT 预览。BACK 用进入设置前的 `reader_settings_t` 再调一次 `apply_settings` 恢复原字体和原锚点后退出；CONFIRM 才调用 `library_service_save_settings()` 持久化。预览失败/字体加载失败保持上一有效页面和设置并提示；`FONT_LIST` 为空时“字体”项显示不可用且不破坏旧会话。
- **线程**：font_catalog/font_provider/face 只在 reader 任务使用，不跨任务共享；`app` 只用事件中的描述符/显示名，不直接打开字体文件；library 任务不再负责字体目录。字体文件名/路径由描述符携带，不再有“字号拼字体路径”约定。`ui_text_*`（[app-ui.md](api/app-ui.md)）继续使用独立的编译期界面字形表，不依赖动态字体。

### 4.6 排版、分页与页面缓存（FR-LAYOUT、FR-SET）

#### 4.6.1 版式参数与 `layout_key`

`reader_settings_t`（API 中为 `{font_face_id, font_size_px, line_spacing_pct, margin_px}`，默认 22 px / 140% / 24 px，合法字号 18/22/26/30，行距 120–200% 步进 10，页边距 16/24/32）由 reader 服务转换为内部 `layout_config_t`：

- 逻辑页面 480×800；四周页边距取 `margin_px`；底部保留固定 40 px 页脚带（不与正文重叠）；内容框 = `x=margin, y=margin, width=480-2*margin, height=800-2*margin-40`。
- `line_height_px = max(round(font_size_px * line_spacing_pct / 100), ascent + descent + line_gap)`（不足字体自然行高时按字体度量钳制）；段落间距取 `line_height_px / 2`（向下取整）；首行缩进取 `2 * font_size_px`。这些派生值存入 `layout_key` 输入，避免实现变化导致旧索引误用。
- `layout_key` = SHA-256 的 128 位截断，对以下字段的**规范字节序列**计算：`book_id(16B)`、`content_version`、正文字体的 face_id/font_version/pixel_size、回退字体 id/version、行高/页边距/内容框、段间距/首行缩进、`font_render_version`（动态字形 hinting/阈值/取整规则）、`rules_version`（覆盖规范块映射、断行/避头尾/分页规则）与 `image_render_version`（图片缩放/抖动规则）。散列算法版本写入索引头。实现不能直接 hash 结构体内存（padding/编译器相关）。

#### 4.6.2 分页与 `page_job`

- `layout` 从 `doc_locator_t start` 开始：`doc_reader_seek(start)` → 取块 → TEXT/HEADING 按字体度量断行/行高/段间距排版（HEADING 用对应级别加大段前/段后或可用字号档位；不要求粗体）；中文按码点宽度断行并执行基本避头尾，英文按空格/连字符断词，超长串按码点强制切分；每行写放置项，字形位图复制到 `page_job` 槽的字形区（同页同码点同 face 的位图去重）。`DOC_BLOCK_BREAK` 在非空页上结束当前页（下一新页从后续块开始）；空白页上的 BREAK 忽略。
- **图片块**：遇到 `DOC_BLOCK_IMAGE` 时调用图片子系统（§4.11）按内容框适配等比例缩放并抖动成 1-bit；若当前页已有内容且剩余高度不够整张图，则在图片定位符处结束当前页（图片定位符成为下一页的 `start`），下一页再解码/放置；若图片单独高于整页则适配到整页内容框。图片不拆页、不放大、水平居中，后面紧跟的段落（图注）按正常文字流继续。图片解码失败时由 §4.11 生成占位+alt 文本块，仍按文字流排版。
- 页面装满/遇到强制分页/EOF 时确定 `next` 定位符：在一段内换行时 = 同 `block_offset` + 消耗的 UTF-8 字节数作为 `text_offset`；块文本全部用尽时 = 下一个块（跳过空行）的 locator；在图片/PAGE BREAK 处换页时 = 该图片块的 locator（图片尚未放置）或后续块的 locator。EOF 时 `has_next=false`。页面起止定位符、`has_prev/has_next`、已知页码/总页数、`layout_key` 构成 `page_job_info_t`。
- **绘制接口**：`page_job` 保存去重后的字形表（度量 + 位图）和按阅读顺序排列的字形放置项 `(x, y, glyph_index)`，以及 1-bit 图片表 `(x, y, width, height, stride, bitmap)`；分别通过 `page_job_visit()`/`page_job_get_glyph()` 和 `page_job_visit_images()` 暴露给 app（图片位图 1=墨、MSB 在左）。app 不用知道排版内部结构或图像编码；也不能修改 job 内存。job 释放后所有位图指针失效；`page_job_release()` 必须且只能由 app 在合成完画布后调用一次（对象池槽归还）。
- **页脚/进度**不是 `page_job` 的一部分，由 reader UI 在保留带中绘制；因此后台索引完成时 app 只需重画页脚并提交 `OVERLAY` 意图（显示服务按基线决定局部更新还是建立基线全刷），无需重新生成整页。

#### 4.6.3 分页索引与后台构建

- 索引 = 页号（0-based）→ 页起始 `doc_locator_t` 的数组，外加固定头：magic、schema_version、`book_id`、`content_version`、`layout_key`、`page_count`、完整性校验。索引文件位于 `/littlefs/reader/index/`（可重建缓存，临时文件+原子替换写入）；载入时任一头字段/校验不匹配即丢弃重建（FR-LAYOUT-004）。
- 打开书时 reader 先尽量载入缓存；缓存缺失/过期时，从当前定位符开始**按需生成当前页**并立即返回，不等待全量分页。随后 reader 任务在命令队列空闲时按小批次继续向后分页并追加索引（如每次 4 页/一个时间片，时间片在 10–20 ms 量级，以实测调）；每完成一批发出 `READER_EVENT_INDEX_PROGRESS`。收到交互请求时优先处理请求，后台索引切片在请求间隙运行，不能占用后续两页的 P95 预算（NFR-PERF-001）。
- 由已知页起点查上一页：`page_index[page_no-1]`；下一页可直接取 `page_job_info.next`。如果索引尚未覆盖向前/目标区域且请求无法从已有索引直接确定，则 reader 从最近已知页起点顺序分页补齐，超时/内存不足返回受控错误，不猜测页码。
- 版式/设置改变：以旧页第一个可见字符的 `page_job_info.start` 为锚点；新 `layout_key` 下旧索引作废（可保留旧缓存文件由 LRU 清理）。reader 从锚点所在块/索引最近安全起点重新分页，返回包含锚点的页；不沿用旧页码（FR-LAYOUT-002）。锚点超出新索引范围时定位到包含该定位符的页或最近前页，最终保存新的页起点。
- 页缓存（PSRAM 2×48,000 B = 96,000 B）仅缓存已渲染成 1-bit 的整页原生/逻辑帧或等价可重放缓存，用于立即重绘返回上一页；缓存命中仍必须经过 `PRESENT` 走正确的刷新策略。缓存键含 `book_id+content_version+layout_key` 和页码/定位符，修改版式即失效。它是加速物，不允许影响定位符正确性。

### 4.7 阅读服务（FR-READ、FR-READ-007、NFR-PERF）

- `reader_service` 在 reader 任务中运行，提供一个命令队列和一个事件回调。命令：`scan_fonts`（重新扫描字体目录）、`open`（带 path、`book_id`、`content_version`、`start_locator`、`reader_settings_t`）、`next_page`、`prev_page`、`apply_settings`、`close_book`。事件：带 `request_id/generation` 的 `PAGE_READY`（携带 `page_job_t*` 所有权）、`FONT_LIST`（目录快照，仅回调期间有效）、`INDEX_PROGRESS`、`CLOSED`、`ERROR`。
- V1.0 对 `app` 保持**单在途命令**：上一个请求未完成时 `app` 合并/暂存用户意图（如目标翻几页），不把每次按键都塞进 reader 队列；若直接调用仍返回 `ESP_ERR_READER_BUSY`。这使页任务池最多占 2 槽、避免重复翻页积压，也简化取消语义。
- **字体目录**：`scan_fonts` 重新扫描 `/sdcard/fonts` 并把有效描述复制进 `FONT_LIST` 回调；扫描也接受目录为空（`count=0`）并在后续 open 时返回 `ESP_ERR_READER_NO_FONT`。目录/引擎接口见 §4.5 与 [font.md](api/font.md)；字体目录更新只在一次完整扫描成功后替换。
- **打开**：通过字体目录解析 `settings.font_face_id`（0=自动选目录中首个有效字体；非 0 必须命中，否则 `ESP_ERR_READER_NO_FONT`）→ `font_face_open(provider, descriptor, font_size_px)`（动态按字号栅格化，内置回退面同字号）→ `doc_reader_open(path)`（`doc_txt`/`doc_epub`）→ 计算 `layout_key`（含 face_id、font_version、`FONT_RENDER_VERSION` 等）→ 查/载入索引 → 按 `start_locator` 生成页任务（按需解包 XHTML、解码/抖动图片、栅格化字形）并把页信息/任务交给 app；随后空闲时构建索引。字体不可用发 `ESP_ERR_READER_NO_FONT`；DRM EPUB 发 `ESP_ERR_READER_DRM`；其它错误按文档/内存错误码发错误事件。新会话递增会话 generation，旧事件即使已入队也会被 app 丢弃。
- 若打开时 `start_locator` 不在已加载的连续索引范围内（索引缓存缺失但书有中间位置进度），先返回 `page_index=UNKNOWN` 的当前页，页脚用占位形式；后台再用增量索引补齐并发出 `INDEX_PROGRESS`，app 用新的页码信息重画页脚。不得为了显示页脚而同步分页到当前页才让首屏出现。
- **翻页**：`next_page` 用当前页的 `next` 定位符；`prev_page` 用当前页在索引中的前一起点（必要时补齐索引）；到达边界时通过 `READER_EVENT_ERROR` 返回 `ESP_ERR_READER_OUT_OF_RANGE`（不产生 `PAGE_READY`），app 显示边界提示且不换页。对同一个命令的重复/迟到响应带同一 request_id，app 只认当前 generation。
- **改设置（含实时字体切换）**：`apply_settings` 用当前页首字定位符作锚点；若 `font_face_id`/字号/行距/页边距变化，从字体目录打开对应描述并设置新像素字号（或切到新字体），计算新 `layout_key`（含 `font_version`/`font_render_version`）、作废旧索引、清相关字形缓存键并生成新页任务（文字重新排版、字形动态栅格化、图片适配）返回 `PAGE_READY`。失败（字体文件缺失/损坏/无可用字体等）不改动当前有效会话/设置，app 保持旧状态并提示（FR-FONT-003、FR-SET-003）。连续调用由 app 在单在途约束下合并。
- **存储写入不由 reader 做**：reader 只读文档和字体，页面索引缓存写由 reader 的 cache 子模块完成；阅读进度由 app 在 `PAGE_READY` 合成完成后调 library 服务保存。因此“改版式/翻页成功”和“进度持久化”是两个有明确确认点的事件，避免 worker 回调里交叉写状态。
- **关闭**：`close_book` 释放 doc_reader、本次打开的字体面（provider/目录可保留供下次打开）、页任务池未交出的 job、取消/丢弃后台索引切片并停止其调度，回调 `CLOSED`。app 在此之前把当前页信息保存/同步给 library flush。

### 4.8 电源、休眠与唤醒（FR-PWR、FR-BOOT-002/004）

1. **空闲判定**：app 用最近一次输入时间戳 + 可配置的空闲超时；当没有在途显示/reader 请求、没有未完成的 library 扫描/写请求、屏幕没有错误弹窗阻塞时进入 `SYSTEM_SLEEP_PREP`。正在刷新时先等 `DISPLAY_DONE`；在途 reader 请求可以等其完成或按 generation 丢弃后等回调（最安全是等当前页任务结束并归还画布）。
2. **保存**：app 用最新页定位符调 `library_service_save_progress()`，再调 `library_service_flush()` 等写入落盘；保存失败则显示错误并允许用户决定仍休眠还是取消（不能静默丢失进度）。
3. **面板睡**：`display_enter_panel_sleep(ds, timeout)`；显示服务确认没有在途 PRESENT，调用 `epd_gdey0426t82_enter_deep_sleep()`，状态 ASLEEP、基线作废。面板无更新超时已睡时幂等。
4. **MCU 深睡**：若板级支持，app 把小的 resume record（magic/CRC、屏幕、book_id、locator、settings 概要）写到 RTC 非初始化内存（16 KB RTC SRAM 的一小块）；按键唤醒源已由 `power_init()` 配置，随后调用 `power_enter_deep_sleep(0)` 进入深睡。PSRAM 内容视为失效，不保存指针。若无 MCU 深睡硬件/未启用，则停在面板休眠并可继续扫描按键（降级路径），不声称已进入深睡。
5. **唤醒**：按键唤醒触发复位/启动代码；`power_get_wakeup_reason()` 报告唤醒来源。app 冷启动 vs 热唤醒分流：热唤醒且 RTC resume record 校验通过且书可打开时，恢复休眠前的屏幕与阅读位置（书本仍按 `start_locator` 打开），首次显示由 display 的 `force_full_next` 强制 `FULL`；记录无效/打开失败则回书库并提示。冷启动一律回书库（不自动打开书）。
6. **不启用无线**：V1.0 不初始化 Wi-Fi/BLE/Thread；不可把“未启用”理解为硬件会自动省电——BSP 应在启动时关闭未用供电/外设时钟；SD 在空闲/休眠前的供电策略由硬件设计（OQ-03）决定，需在板级实测。

### 4.9 书库、设置与进度（FR-LIB、FR-SET、FR-PROG）

- **书库服务**在 library 任务中运行；app 通过 `library_service_scan()` 发起扫描，事件回调中拿到扫描快照（仅回调期间有效，app 复制所需字段）。扫描：尝试挂载/重试 SD → 遍历书库目录 → 过滤 `.epub`/`.txt`、隐藏文件和临时文件 → 对每个文件按大小+头/中/尾采样计算 `book_id` 和 `content_version`（128 位内容指纹，非安全用途）→ 用本任务内临时 `doc_reader` 探测元数据（EPUB 取 OPF 标题/作者/语言；失败/TXT 回退 basename，`readable=false` 仍列出）→ 读取与该书匹配的进度 → 以标题/路径稳定排序 → 回调 `SCAN_DONE`。扫描期间继续处理 app 的输入，不能被 library 任务阻塞（FR-LIB-001/002/005）。
- **标题**：EPUB 优先使用 OPF 标题/作者（缺失用去扩展名的文件名回退）；TXT 取 basename（UTF-8，去扩展名，过长截断加省略号）；不解析 TXT 正文元数据。书库排序按标题（稳定 UTF-8 大小写不敏感比较）再按路径，保证重启后一致。
- **设置**：NVS namespace `reader`、key `settings` 存带 `schema_version + 各字段 + CRC32` 的 blob。启动时同步加载/校验，缺失或损坏回退默认（22 px/140%/24 px/默认字体 face_id）；`library_service_save_settings()` 在 library 任务里异步写 NVS 并回调成功/失败；`reader_settings_validate()` 检查字号/行距/页边距/face_id 合法值。
- **进度数据库**：LittleFS 上两个固定文件 `progress.a`/`progress.b`（或等价双槽），每次提交写当前非活动槽：记录头（magic、schema、seq、数量、CRC）+ 每条 `{book_id(16B), doc_locator_t, updated_at, crc}`；`fsync` 后写下一个 seq；读取时选 seq 最大且 CRC 正确的槽，坏槽回退另一个，二者都坏则空库（绝不崩溃/清空书籍）。写入队列在 library 任务内合并同一本书的重复保存，按“最后一次请求赢”防抖（如稳定 1 s 后落盘，具体时间配置）；`library_service_save_progress()` 非阻塞，`library_service_flush()` 等待已入队写请求完成或超时。
- **索引缓存**：reader 负责 `/littlefs/reader/index/` 的读写，规则见 §4.6.3；缓存坏了只是重建，不影响进度。书库记录/进度/索引都按 `book_id` 关联，路径仅用于找文件（FR-PROG-003）。
- **容量与失败**：书库快照/进度/索引池有上限；到达上限返回受控错误或忽略可丢弃缓存，不动态扩容；SD 挂载失败/拔卡通过 `ESP_ERR_READER_IO` 返回，app 显示错误，不清空已有的合法进度。

### 4.10 UI/GFX 交互设计（FR-UI、FR-INPUT、NFR-PERF）

- 书库屏幕：标题/提示行（“书库”/扫描状态）、可视列表（选中项反色）、固定页脚（可用键提示/空态说明）。长列表按选中项滚动，选中项始终在可视区。
- 阅读屏幕：`page_job` 字形与图片 blit 到内容区（图片 1=墨，调用 `gfx_blit_mask`；布局保证图文/图片互不重叠）；页脚绘制书名截断和页码信息（两者已知 `n/N`，仅当前页号已知 `n/…`，都未知用占位，索引补齐后更新）；覆盖层（菜单/设置）可在不重排正文的情况下绘制在画布上，提交时用 `OVERLAY` hint（关闭时再画回正文，由显示服务决定局部/全刷）。
- 菜单/设置：阅读菜单项包括“字体/字体大小/行距/页边距（显示当前值→进入调整）/清除残影/恢复默认设置/返回书库/进入休眠”。这些项只用 `PREV/NEXT/CONFIRM/BACK` 操作。进入“字体”项时 app 用 `reader_service_scan_fonts()` 的最新 `FONT_LIST` 显示名循环；每次选择变化都发 `reader_service_apply_settings()` 并在 `PAGE_READY` 后原地预览（app 合并快速按键，始终发最新目标；设置层保持打开）。`BACK` 恢复进入设置前的 `reader_settings_t`（再经一次 `apply_settings` 回到原字体/锚点）后关闭子层；`CONFIRM` 后才更新 app 设置并调 `library_service_save_settings()`；失败保持原有效页面/设置并提示。字号/行距/页边距调整走同一应用流程。`BACK` 优先关闭子层，不退出阅读。
- 错误/确认对话框：至少一行中文说明 + 一个“返回/取消”安全项；对可重试错误提供“重试”。对话框显示期间不响应被其遮住的底层动作，避免误触到隐藏的翻页/打开。
- 界面状态变化都经 app 状态机产生一次重绘；屏幕的 `render` 是纯绘制（不能调服务、不能读 SD、不能阻塞）。`gfx` 自动把绘制范围加入脏矩形；整屏切换/底页变化由 app 显式 `gfx_damage_mark_full()` 覆盖。
- app 在 `display_present()` 后到 `DISPLAY_DONE` 之间仍处理按键和状态，但不能渲染。`render_pending` 只记最新状态，回调归还画布后立即重画；因此实屏上的选择可能跳过中间项，但最终状态一致，满足“慢刷新不冻结输入”。

### 4.11 图片与 1-bit 渲染子系统（FR-IMG）

- **位置与边界**：图片管线属于 reader 任务，入口是 `image_decode_fit(doc, blob_ref, max_width, max_height, bitmap_buf, bitmap_cap, &result)`（[api/image.md](api/image.md)）。它只依赖文档层的 `doc_reader_open_blob()` 字节流，不依赖字体/UI/显示服务；输出 1-bit 位图的 `1=墨、0=背景`（与字形掩码一致），由 layout 放进 `page_job`，app 最终只用 `gfx_blit_mask()` 画到画布。V1.0 只处理块级图片（EPUB `img`；行内小图与简单 SVG 位图包装为 P1），不实现矢量渲染、动画、视频或远程图片。
- **格式与解码**：按文件魔数识别 JPEG（基线/常见渐进式）、PNG（常见色型、调色板、透明通道、非动画）、GIF（只取首帧）和未压缩 BMP（24/32 位）；透明/半透明先合成到白底，再做黑白抖动。SVG 矢量、WebP、AVIF、动画帧不作为 P0 支持。解码器选型必须满足流式/降采样与许可要求（实现阶段确认）；遇到不支持的编码变体/损坏数据返回 `ESP_ERR_NOT_SUPPORTED`/`ESP_ERR_READER_FORMAT` 并由 layout 走占位。
- **缩放/排版**：`image_decode_fit()` 在 `max_width×max_height` 内容框内按源图宽高比等比缩小，不放大超过源像素尺寸；使用整数/定点计算避免比例误差。layout 以内容列宽 × 整页内容高调用它：若当前页为空则直接放置（比整页高的图已由适配缩到框内）；若当前页已有内容且剩余高度不足，则在图片块 locator 处结束当前页，下一页从该图片块重新生成；图片水平居中，高度加固定图后间距后继续排后续文字。图片是单个不可拆的页内元素，绝不跨页切半、不越出内容框、不遮文字。
- **1-bit 规则**：把 RGB/灰度转为亮度，透明合成白底；PNG 调色板直接查色，BMP/GIF 同理。v1 采用**固定 4×4 有序抖动（Bayer）**，阈值写入只读常量表；版本号 `image_render_version=1` 进入 `layout_key`、页索引和页缓存键。改变亮度公式/阈值/算法必须提升版本并重跑黄金位图测试。算法确定性（同源图、目标框、版本 → 同字节位图）由主机单测保护。
- **流式内存约束**：高分辨率源图不得整张解码成 RGB/RGBA 常驻；解码器必须按行带/降采样读取（JPEG 可利用缩放 DCT，PNG/BMP 按行/带流式处理），使用设计 §3.3 的 768 KiB 文档/图片工作池中的固定子缓冲完成扫描、Huffman/zlib 状态、调色板、行缓冲和抖动；输出直接写入调用者提供的 `page_job` 位图区。最大图片输出 = 448×728 像素的 1-bit 位图约 40,768 B，放在 96 KiB 的 page_job 槽内；图片工作缓冲与页任务缓冲分离，离开页面后随机位图/页槽一起释放，不建立“全书图片库”或源图 RGB 缓存。
- **失败隔离**：`doc_reader_open_blob()`、解码或缩放失败不产生 reader 错误事件，也不终止整本书；layout 将图片块替换为占位块（用内置回退字体绘制 `[图片无法显示]` + 截断/转义的 alt 文本，必要时占用多行）并照常继续后续块。坏图不能改变其他页的正文顺序/定位符语义；若占位也放不进 96 KiB 页任务，则 page_job 按行/带拆分或返回受控 `ESP_ERR_NO_MEM`（FR-LAYOUT-005）。
- **缓存与 P1 扩展**：渲染页 LRU（96,000 B）缓存的是已合成页的 1-bit 帧，命中时可跳过 XHTML 解析/图片解码，但仍经过显示服务的 PRESENT；任何 `book_id+content_version+layout_key`（含 `image_render_version`）变化使其失效。封面缩略图、简单 `<svg><image>` 位图包装和行内小图（P1）复用同一解码/缩放/抖动核心，不新增第二套图片管线；在 C 接口稳定前不进入 V1.0 验收。
- **测试与性能**：主机侧用极小 JPEG/PNG/GIF/BMP 与透明/调色板夹具、损坏字节流、4000×6000 头信息/合成数据检查缩放尺寸、1-bit 位图黄金样本、确定性和内存池；真机按 NFR-PERF-001 测纯文字页、小图页和整页大图页的准备耗时，并确认整页大图不触发 PSRAM 池溢出或电子纸花屏。解码时间由 reader 任务承担，app/display 输入管线仍按 20 ms 节拍处理按键。

## 5. 内存、Flash 与时间预算

- 具体 SRAM/PSRAM 表见 §3.3；所有池在启动时分配并打印/记录预算；单元测试和固件 instrumentation 记录当前/最小剩余堆与各任务 high-water。任何新增缓存必须先有固定上限和回收策略，再调整需求中的 NFR-MEM-001，不能顺手扩大。
- Flash：8 MB 分区见 §3.2；app 镜像大小在每次 CI/发布构建记录，超 3 MiB 槽位或 OTA 双槽布局不满足时先削减演示资产/日志/功能，不得把书或正文字体文件重新塞进 app 槽。演示位图 `main/assets` 不进生产固件。
- 时间预算：定义“准备时间 = reader 从收到 open/next/prev/apply_settings 到发 PAGE_READY 的时间”，不含 app 合成画布与电子纸刷新；“显示准备时间 = display 从收到 present 到开始驱动刷新”；“刷新时间 = 驱动内部 SPI 写入 + BUSY 等待”；app 事件延迟单独测量。验收基线按需求 NFR-PERF-001：20 MB TXT 冷打开 ≤2 s、翻页准备 P95 ≤250 ms；标准 EPUB 3 夹具冷打开 ≤3 s、纯文字/小图页 P95 ≤500 ms、整页大图页 ≤1.5 s（均含动态字形栅格化和图片解码，不含电子纸刷新）；NFR-PERF-002 输入在 app 可调度时 50 ms 内处理。主机/设备 tracing 在每个请求上记录这些时间，测试夹具、字体与 SD 型号随报告保存。

## 6. 并发、所有权与错误处理

- **唯一所有者**：画布（APP↔DISPLAY 令牌）、EPD 句柄（display 任务）、文档/字体 provider（reader 任务）、进度/设置数据库（library 任务）、SPI2 总线锁（BSP）。不通过共享可变结构“顺便”访问别人的资源；状态查询必须经线程安全快照或 owner 任务事件。
- **队列**：命令/事件消息为小定长值 + 句柄；`page_job_t*`、书库快照等大对象从各自池/临时缓冲转移并在回调说明的时点归还。超出容量返回 `ESP_ERR_READER_BUSY` 或有界丢弃可丢弃的进度合并请求；确认/错误事件不静默丢弃。
- **回调规则**：回调在服务任务上下文执行，不能阻塞等待 app 任务处理（可用有界非阻塞入队；若队列满则记录错误并重试/保持对象，不睡眠等 app）；不能在回调中销毁/重启同一个服务或递归调用 `*_present()`/`*_send()`。
- **错误分类与映射**：参数错误 `ESP_ERR_INVALID_ARG`，生命周期错误 `ESP_ERR_INVALID_STATE`，资源忙/队列满 `ESP_ERR_READER_BUSY`，内存池尽 `ESP_ERR_NO_MEM`，超时 `ESP_ERR_TIMEOUT`，文件格式/编码 `ESP_ERR_READER_FORMAT`/`ESP_ERR_READER_ENCODING`，加密/DRM `ESP_ERR_READER_DRM`，无可用正文字体 `ESP_ERR_READER_NO_FONT`，存储 I/O `ESP_ERR_READER_IO`，已取消/被新 generation 取代 `ESP_ERR_READER_CANCELLED`。完整定义见 [api/README.md](api/README.md)。错误不得被静默吞掉：回调带状态码，app 把它变成用户可理解的提示和下一步动作。
- **错误恢复策略**：缓存/索引损坏直接丢弃重建；进度/设置损坏回退备份/默认；字体文件不可用/目录为空时保留旧页并提示、启动时按 FR-FONT-003 回退首个有效字体；单个坏/不支持字体在扫描时跳过，不阻塞其他字体；显示超时重初始化一次后报错；reader 失败释放本次会话页任务并允许返回书库；SD 错误进入错误态并可重试扫描；DRM/不支持的 EPUB 给专门错误提示，不尝试绕过；图片解码失败由 layout 用占位+alt 降级，不影响整本书。所有重试次数、队列长度、缓存容量为常数或配置项，测试覆盖边界。
- **可观测性**：启动日志打印模组/PSRAM/分区/配置版本、服务创建结果与内存池预算；运行期按需输出 request_id/generation、模式、刷新耗时、重试次数、各任务最小堆/high-water；禁止打印整页正文、SD 文件内容或进度定位符以外的大块数据。日志级别/输出量不破坏 NFR-PERF（只在异常或调试级别输出细节）。

## 7. 测试与验证设计（NFR-TEST、NFR-REL、验收 AC-01–17）

| 层次 | 方法 | 重点覆盖 |
| --- | --- | --- |
| 主机单元测试 | C 迭代器/纯状态机测试；`doc_source`、字体夹具（TTF/OTF/缺字/坏字体/重复）、图片夹具、显示/存储 fake | UTF-8/GB18030/CRLF/长行分块、EPUB ZIP/OPF/XHTML/CSS、定位符 seek 重放、字体目录发现/显示名/face_id 稳定性、单字形栅格化黄金位图与缓存键、图片缩放/抖动、断行与避头尾、layout_key 稳定性/失效、页索引、进度双槽、脏矩形、刷新策略、队列/generation/所有权（AC-02/03/06/08/09/12/13/14/15/17） |
| 主机集成测试 | fake display 记录模式/窗口/顺序并比对重绘画布；fake storage 返回短读/IO/慢速；fake 字体引擎/图片解码器与坏字体/坏图注入 | 页面/菜单/对话框流程；字体实时预览→PAGE_READY→重启/取消的回滚；图文分页/整图移页；坏图占位；旧 generation 丢弃；队列反压；池耗尽错误路径（AC-04/05/07/09/13/15/17） |
| S3 上屏冒烟 | M0 非对称图案锁定原生帧映射/位序；逐像素比对整屏与局部刷新结果；`load_base_map` 等价性验证；深睡/唤醒；EPUB 图文/灰度抖动实屏样张；动态 TTF/OTF 字形实屏样张 | FR-DISP-001/002/004/006/007、FR-PWR-001/002/004、FR-IMG-001–005、FR-FONT-001/002、NFR-COMPAT-001（AC-04/11/13/15/17） |
| 设备故障注入 | 可控 BUSY 超时/驱动错误、拔 SD、坏 TXT/EPUB/DRM、坏字体/字体删除/空字体目录、坏图片、断电写阶段注入、坏 NVS/索引/进度 | FR-BOOT-004、FR-DISP-005、FR-LIB-005/006、FR-DOC-002/006、FR-FONT-003、FR-IMG-001/005、FR-PROG-002、NFR-REL-001/002/003（AC-05/06/07/08/12/14/15/17） |
| 设备性能/内存/功耗 | 20 MB TXT 与标准 EPUB（含图）各 500 次翻页/字体切换循环；记录准备/刷新/输入延迟、PSRAM 字体引擎池占用与堆/栈水位；标准条件测待机与每页能耗；跑 AC-16 转换输出回归 | NFR-MEM-001/002、NFR-PERF-001/002/003、NFR-POWER-001、FR-DOC-007、FR-FONT-001/002（AC-10/11/15/16/17） |

- 上屏验证必须先于 UI/文档功能开发：坐标映射/帧顺序错误会让所有上层测试都“看起来像排版 bug”。M0 的通过标准是固定图案 + 文本小样 + 菜单局部覆盖层在真实面板上逐像素/肉眼可重复。
- 测试数据：`test/fixtures` 放小型 UTF-8/GB18030/CRLF/BOM/非法编码/超长行/中英混合标点、EPUB2/EPUB3（正常、DRM、损坏、无 DRM、带图/缺图）、JPEG/PNG/透明/GIF/BMP 与损坏图片夹具；大文件（20 MB）与 4000×6000 测试图用确定性生成脚本产生，不提交进 Git。字体夹具使用许可证允许再分发的 2 个测试 `.ttf`/`.otf`（一个含缺字）+ 1 个坏文件，放 `test/fixtures/fonts/` 并以黄金字形位图校验；不再需要 `tools/font_pack` 点阵包生成工具。AC-16 的转换样本及输出 EPUB 用独立 `test/fixtures/convert/` 管理。
- 每个需求 ID 至少有一个自动化或半自动验证项；验收场景 AC-01–17 是发布门槛，主机 fake 覆盖与真机冒烟缺一不可。图片/字体测试同时校验尺寸/宽高比/像素黄金文件，不能只看“屏幕上似乎有图/字”。

## 8. 实施边界与后续扩展

按风险顺序分阶段，不改变本文公开契约：

1. **M0 硬件/驱动地基**：BSP 总线管理器、S3 引脚、输入扫描、单画布与显示任务、刷新状态机、原生帧/局部/休眠冒烟。先验证 `load_base_map` 方案与窗口对齐；此时还没有文档/排版/UI。
2. **M1a 基础阅读器**：storage/library 任务、TXT 适配器（UTF-8/GB18030）、动态字体引擎/目录/回退/缓存、分页与后台索引、reader 服务、书库/设置/进度、app/UI 四键流程、面板休眠与可用的 MCU 深睡/唤醒路径。用 TXT 打通整条阅读链路并在真机校准字体池/PSRAM、栅格速度与刷新阈值。
3. **M1b EPUB、图片与字体实时切换（V1.0 验收范围）**：`doc_epub`（ZIP/OPF/XHTML/基础 CSS/元数据/错误分类）、`image` 解码/缩放/抖动、`page_job` 图片放置与 96 KiB 槽、图文分页与占位、书库 EPUB 元数据扫描、PC 导入转换工具、设置里的字体实时预览/取消/保存与 AC-13–17。必须用真机确认大图/EPUB/动态字体性能、PSRAM 池上限和 1-bit 观感。
4. **后续**：目录/章节导航、书签/搜索、封面缩略图与 P1 样式/行内图、TTC/可变/彩色字体、OTA/回滚、联网导入等各自走需求变更 + 扩展 API；V1.0 的模块边界预留注册点（`doc_format_ops_t`、`display` hint 枚举、`library_service` 事件、`image` 解码核心、font catalog/engine 接口），不准在现有模块中塞格式分支或额外缓存。

**明确不做**：在 app 任务内直接读 SD 或等 BUSY；给 UI/文档层暴露 SSD1683 命令；用整屏双缓冲取代所有权模型（V1.0 不启用；如果后续证明必要，要作为设计变更重新评审内存与刷新正确性）；在 V1.0 升级 ESP-IDF 6.x 或换成 S31。硬件/产品待确认事项见 [requirements.md](requirements.md) §9；设计实现中若需要改这些基线，先记录评审结论，再同步更新三份文档。
