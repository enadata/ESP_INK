# 应用与 UI API：入口、屏幕契约、动作与内置文本

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/app/include/app.h`、`components/ui/include/ui.h`。
> 相关设计：[design.md](../design.md) §4.1、§4.5、§4.10、§4.11、§6；相关需求：FR-BOOT-001–004、FR-UI-001–005、FR-INPUT-001/002、FR-READ-006、FR-DOC-001/006/007、FR-IMG-001–005、FR-FONT-001–004、FR-SET-001–003、FR-PWR-001/002/004。

## 1. 应用入口（`app.h`）

```c
#include "esp_err.h"

/* app_run() 的缩写：定义见 app.c。整机唯一入口，main.c 只调用它。
 * - 完成平台/存储/显示/服务初始化并进入应用事件循环，正常运行时永不返回；
 * - 致命初始化失败：在可用时显示错误路径，尝试受控复位/进入安全空闲，不无限快速重启；
 * - 返回值只用于宿主测试/无法继续运行的初始化失败。正常固件不会走到返回。 */
esp_err_t app_run(void);
```

`app_run()` 内部固定负责（app 不依赖调用者提前初始化任何显示/reader/library 服务）：

1. 初始化 NVS/平台并调 `bsp_init()`、`storage_init()`、`power_init()`、`input_init()`；
2. `library_settings_load()` 取得生效设置（坏设置回退默认）；
3. `doc_manager_init()` 注册内置 TXT/EPUB 格式适配器（必须在 library 任务的元数据探测和 reader 任务启动前完成）；
4. `gfx_create_canvas()`、`display_service_create()`、`library_service_create()`、`reader_service_create()`；所有失败都走错误路径并释放已创建的资源；
5. 向 reader 服务发起 `reader_service_scan_fonts()`（异步扫描 `/sdcard/fonts` 的 `.ttf`/`.otf`），收到 `READER_EVENT_FONT_LIST` 后把最多 16 个 `font_face_descriptor_t` 值复制进 app 字体目录状态并标记字体就绪；字体扫描期间书库/设置仍可操作，若用户过早打开书，app 等待字体目录结果或把后续 `ESP_ERR_READER_BUSY` 转为重试；
6. 根据 `power_get_wakeup_reason()` 与 RTC 恢复记录选择初始屏幕（冷启动进书库；有效的深睡唤醒恢复原屏幕/书/位置；恢复失败进书库并提示）；
7. 进入 app 事件循环（20 ms 输入扫描节拍、输入动作、display/reader/library 完成事件、内部定时器）。除 app 自己的事件循环外，**屏幕代码不直接调用 reader/library/display 服务**。

app 生命周期约束：

- 事件队列、屏幕栈、设置值、当前书库/阅读状态都归 app 任务所有，不在任务外暴露可写指针。服务回调只把事件值/转移的所有权投递到 app 队列，不直接调用屏幕。
- app 在 `display_present()` 成功后失去画布写权限；在 `DISPLAY_DONE` 回调归还前只能处理状态、合并请求，不能调用 `gfx` 写函数或再次 `display_present()`。`render_pending` 只保留最新状态，回画布后重画（FR-READ-004、NFR-PERF-002）。
- 进入系统休眠前 app 按设计 §4.8 固定顺序：等待当前显示结束 → 进度 `library_service_save_progress()` → `library_service_flush()` → `display_enter_panel_sleep()` → 写 RTC resume record → `power_enter_deep_sleep()`（平台不支持时走面板休眠降级并记录）。
- 关机/测试销毁顺序与创建相反：停止并销毁 reader → library（已 flush）→ display → gfx → 平台；有在途任务时销毁函数返回 `ESP_ERR_READER_BUSY`，app 不得跳过等待。

## 2. 语义动作与屏幕契约（`ui.h`）

### 2.1 动作和效果

```c
#include "gfx.h"
#include "reader_types.h"

typedef enum {
    UI_ACTION_PREV = 0, /* 上一项/上一页 */
    UI_ACTION_NEXT,     /* 下一项/下一页 */
    UI_ACTION_CONFIRM,  /* 确认/进入 */
    UI_ACTION_BACK,     /* 返回/取消/关闭覆盖层 */
    UI_ACTION_MENU      /* 打开/关闭菜单（可由 BSP 把物理组合映射到 INPUT_KEY_MENU 产生） */
} ui_action_t;

typedef enum {
    UI_EFFECT_NONE = 0,
    UI_EFFECT_READER_PREV,      /* 阅读页请求上一页（app 做请求合并/边界处理） */
    UI_EFFECT_READER_NEXT,      /* 阅读页请求下一页（app 做请求合并/边界处理） */
    UI_EFFECT_OPEN_BOOK,       /* 打开书库 index 字段指向的书 */
    UI_EFFECT_BACK,            /* 关闭当前覆盖层；如果无覆盖层则回退到父屏幕（阅读页回书库） */
    UI_EFFECT_OPEN_READER_MENU,/* 在阅读页上打开菜单覆盖层 */
    UI_EFFECT_OPEN_SETTINGS,   /* 打开设置（可带 settings 字段中的当前设置） */
    UI_EFFECT_APPLY_SETTINGS,  /* 请求应用 settings 字段并实时预览（不保存；app 调 reader_service_apply_settings） */
    UI_EFFECT_COMMIT_SETTINGS, /* 确认当前预览设置：等当前 PAGE_READY 成功后保存到 library/NVS */
    UI_EFFECT_CANCEL_SETTINGS, /* 取消预览：用进入设置前的设置恢复原字体/锚点，退出且不保存 */
    UI_EFFECT_CLEAN_SCREEN,    /* 清残影：下一次 PRESENT 使用 DISPLAY_HINT_FORCE_CLEAN */
    UI_EFFECT_RETRY,           /* 重试当前失败操作 */
    UI_EFFECT_ENTER_SLEEP      /* 进入系统休眠流程 */
} ui_effect_kind_t;

typedef struct {
    ui_effect_kind_t kind;
    uint32_t index;            /* OPEN_BOOK：书库列表中的索引；其它效果忽略 */
    reader_settings_t settings;/* APPLY_SETTINGS/OPEN_SETTINGS 使用；其它效果忽略 */
} ui_effect_t;
```

| 动作/效果 | 约定 |
| --- | --- |
| 动作来源 | `INPUT_KEY_PREV/NEXT/CONFIRM/BACK/MENU` 的去抖**按下沿**分别映射到同名 `UI_ACTION_*`；松开沿不产生动作；V1.0 输入层不做长按/自动连发 |
| `render` | 同步、纯绘制：只能读屏幕状态 + 调 `gfx` / `ui_text_*`，不得调用 `reader/library/display`、不得读 SD、不得阻塞；屏幕代码不能直接修改 app 的服务状态，只能修改屏幕局部状态并返回 effect |
| effect 处理 | `on_action`/`enter` 返回后由 app 异步执行 effect：成功则不立即 await；屏幕通过 app 的新状态/事件重新渲染。`UI_EFFECT_NONE` 表示按键已被消费但无后续效果；未被消费的动作由 app 决定是否忽略或作提示 |
| 覆盖层 | 菜单/对话框/设置作为屏幕栈上层项存在；当覆盖层在栈顶时只有它的 `on_action` 收到输入。`BACK` 在其内返回 `UI_EFFECT_BACK` 关闭自身，不能从底层页面“穿透” |
| 生命周期 | `enter(ctx)` 在屏幕成为栈顶/开始生效时调用一次（可分配屏幕状态）；`leave(ctx)` 在屏幕被弹出/销毁前调用一次（释放其状态/缓冲）；app 保证不交叠调用同一屏幕的 enter/leave，且不会在某个回调执行中重入自身 |
| 错误/处理中 | `enter` 返回错误时 app 将其转为错误弹窗；`on_action` 必须是无失败返回值的纯同步逻辑，耗时/可能失败的操作只能返回 effect 由 app 调服务并通过事件回流 |

屏幕抽象（所有屏幕模块实现该契约；由 app 路由创建/压栈，不对外导出可写句柄）：

```c
typedef struct {
    const char *name; /* 静态名称，调试/日志用，不能为 NULL */
    /* 初始化/恢复屏幕局部状态；arg 为 app 传给该屏幕的只读上下文（可为 NULL），只在调用期间有效。
     * 成功返回 ESP_OK 并写 *out_ctx；失败不留下半初始化状态。 */
    esp_err_t (*enter)(const void *arg, void **out_ctx);
    /* 屏幕被弹出或销毁前调用，释放 out_ctx；允许 NULL。 */
    void (*leave)(void *ctx);
    /* 处理一个语义动作并返回至多一个效果；不能阻塞、不能调用服务。 */
    ui_effect_t (*on_action)(void *ctx, ui_action_t action);
    /* 把当前屏幕内容画到 canvas（逻辑坐标 480×800）。只能调用 gfx/ui_text；可依赖画布上已有底页，
     * 但需要自行保证本屏幕所占区域的像素完整（覆盖层可只画自身区域）。 */
    void (*render)(void *ctx, gfx_canvas_t *canvas);
} ui_screen_ops_t;
```

**V1.0 屏幕职责清单**（界面文案与视觉细节由 UI 实现定义，这里约束行为）：

`render` 需要的动态数据（当前页 job 指针、页信息、设置值、书库列表等）由 app 放在 app 拥有的 view-model 结构中，并通过屏幕的 `ctx` 内的借用指针提供；app 在服务事件到达时更新这些 view-model，屏幕不能释放或跨任务保存这些指针。

| 屏幕/层 | enter 时数据 | 按键/效果 |
| --- | --- | --- |
| 启动/加载 | 启动状态 | 纯展示；app 完成后自动转入书库/恢复的屏幕，不接受未定义动作 |
| 书库 | app 持有的书库快照/选中索引/扫描状态（EPUB/TXT，标题、作者、格式、可读状态） | PREV/NEXT 移动选中；CONFIRM → `OPEN_BOOK(index)`；MENU 或 CONFIRM 在无书时提供刷新；BACK 忽略并提示；列表长于一屏时选中项始终可见；显示标题/作者（作者空则省略）与不可读/DRM 标记 |
| 阅读 | 当前 `page_job_t*`（只读借用，不归屏幕释放，含字形与图片放置项）、`page_job_info_t`、标题、显示中的菜单/等待状态 | PREV → `READER_PREV`、NEXT → `READER_NEXT`（app 负责单在途合并）；CONFIRM/MENU → `OPEN_READER_MENU`；BACK → 保存进度并返回书库；屏幕绘制正文、图片、页脚（不拥有 job 生命周期；`page_job_visit` + `page_job_visit_images`） |
| 阅读菜单 | 当前设置、进度信息 | PREV/NEXT 移动项；CONFIRM 进入或调整；BACK 关闭覆盖层；项包括字体、字号、行距、页边距、清除残影（CLEAN_SCREEN）、恢复默认、返回书库、进入休眠 |
| 设置 | 当前 `reader_settings_t`、进入设置前的原始设置副本、app 字体目录描述符（显示名/ID）、正在编辑的副本 | PREV/NEXT 修改/移动；在“字体”项上 PREV/NEXT 切换到相邻可用字体；每次值变化返回 `APPLY_SETTINGS(preview_settings)` 让 app 给 reader 做实时预览；CONFIRM 返回 `COMMIT_SETTINGS` 提交当前预览并保存；BACK 返回 `CANCEL_SETTINGS` 取消并用进入设置前的原始设置恢复字体/锚点；app 等对应 `PAGE_READY` 后才更新预览或保存到 `library_service_save_settings()` |
| 错误/确认对话框 | 错误码/提示、可选的重试操作 | CONFIRM 执行安全动作（返回/重试）；BACK 等同取消；不得吞掉动作后死锁；app 根据错误类型决定可用效果 |

- `page_job_t*` 归 app 所有：屏幕只是借用并在 `render()` 中读取（必须同时渲染字形和 `page_job_visit_images()` 返回的图片）；app 在合成到画布后释放 job（通常在 `render` 返回之后、PRESENT 之前）。屏幕的 `leave` 不能释放 job。
- UI 的 `ui_effect_t` 由 app 统一翻译为 reader/library/display 调用；屏幕不得直接调用服务，保证键盘/测试可以在无硬件时驱动所有屏幕逻辑。

**字体实时预览/取消/保存（app 路由）**：

- 进入设置时 app 保存 `original_settings`，必要时调用 `reader_service_scan_fonts()` 确保字体目录是新的；`FONT_LIST` 的显示名数组（≤16）进入设置 view-model；目录为空时“字体”项显示不可用/提示，不提供不存在的选项。
- `on_action` 每次在字体项切换到新 `font_face_id` 都返回 `APPLY_SETTINGS`（`font_face_id` 0=自动，或目录中的非 0 ID）。app 用当前页 `start` 作为锚点调用 `reader_service_apply_settings()`；reader 单在途时把快速连续选择合并成**最新**目标设置，前一个结果到达后若 `generation` 匹配但不再是当前预览目标，则按最新预览意图继续请求（不把中间字体长期显示）。
- 每次 `PAGE_READY`（预览）到达：app 更新屏幕的 view-model，将新页合成到画布并 PRESENT（实时看到新字体的分页/字形），但不写 NVS。`FONT_LIST`/字体失败时保持上一个有效页面并回到设置提示。
- `CANCEL_SETTINGS`（BACK）：若当前有未确认预览，app 用 `original_settings` 再发 `apply_settings` 回到原字体的原锚点页，收到 `PAGE_READY` 后退出设置且不保存；若预览请求在途，先等其完成或忽略过期 generation 再继续恢复流程，不能让旧 PAGE_READY 覆盖取消后的状态。
- `COMMIT_SETTINGS`（CONFIRM）：等当前预览的 `PAGE_READY` 成功（失败则不能确认成功）→ 更新 `app.settings` 为预览值 → 调 `library_service_save_settings()`，通过 `LIBRARY_EVENT_WRITE_DONE(kind=SETTINGS)` 确认落盘；保存失败保留上一个有效保存值并提示。之后退出设置，保留页锚点。

### 2.2 内置界面文字（`ui.h`）

界面文案和简单标题使用编译进应用的 1-bit 回退字形表，不依赖 SD 动态字体、`font_provider` 或 reader 任务：

```c
#define UI_TEXT_SIZE_SMALL  16u /* 像素字号档位；内置字形表必须覆盖这些档位 */
#define UI_TEXT_SIZE_NORMAL 20u
#define UI_TEXT_SIZE_LARGE  24u

/* 单行文本逻辑宽度（像素）；text 为 UTF-8，NUL 结尾；未知字符按内置替换字形计宽。 */
uint16_t ui_text_measure(const char *text, uint16_t pixel_size);

/* 从 (x,y) 作为左上角画一行文本到 canvas，颜色为 ink_color；越界由 gfx 裁剪。
 * 不换行、不自动截断；pixel_size 不在内置档位时返回 ESP_ERR_INVALID_ARG 并什么也不画。 */
esp_err_t ui_text_draw(gfx_canvas_t *canvas, uint16_t x, uint16_t y,
                       uint16_t pixel_size, gfx_color_t ink_color, const char *text);

/* 把 src 截成不超过 max_width 的单行 UTF-8 文本，超长加 "…"，结果写入 dst（成功时 NUL 结尾）。
 * 参数非法/容量不足返回 ESP_ERR_INVALID_ARG/ESP_ERR_INVALID_SIZE；dst 失败时尽量写空串。
 * 只做界面按钮/标题这种短文本，不用于正文排版（正文走 font/layout）。 */
esp_err_t ui_text_ellipsize(const char *src, uint16_t pixel_size, uint16_t max_width,
                            char *dst, size_t dst_cap);
```

| 函数 | 上下文 | 说明 |
| --- | --- | --- |
| `ui_text_measure` | app task | 纯函数；返回宽度，不分配内存；传入 NULL 按空串处理/返回 0 |
| `ui_text_draw` | app task（持画布令牌） | 只通过 `gfx_blit_mask` 写入；非法字号/NULL canvas 返回 `ESP_ERR_INVALID_ARG`；字形表在 flash 中只读，不产生 SD I/O |
| `ui_text_ellipsize` | app task/屏幕 render 之前的逻辑 | 在 UTF-8 码点边界截断并加省略号；不修改源串；容量不足返回 `ESP_ERR_INVALID_SIZE` 并保证不越界 |

内置界面字形表必须覆盖：全部屏幕/菜单/错误提示中的中文字符、ASCII 字母数字标点和省略号（含“文件受 DRM 保护”“图片无法显示”“未找到可用字体”等 EPUB/图片/字体错误文案）；生成库存放于 `components/ui/` 的只读数据段，由自动化脚本校验“界面字符串集合 ⊆ 字形覆盖集合”。界面文字不在运行时从 SD 字体加载，避免字体目录为空/字体文件损坏导致人机界面失语（FR-FONT-003）；`[图片无法显示]` 占位用同一内置回退面绘制，而不是要求图片或正文字体可用。

## 3. 事件流转与示例

```text
无独立输入任务：app 每 20 ms 调 input_scan() → 按下沿映射成 ui_action_t
  → 当前栈顶屏幕 on_action() → ui_effect_t
  → app 执行 effect（如 reader_service_next_page()/display_present()）
  → reader/display/library 任务完成后回调，只向 app 队列投递事件
  → app 更新状态、调整屏幕栈/数据、请求重绘 → 若持画布则 render + PRESENT
```

```c
/* 阅读页 on_action 简化示例（屏幕不直接调服务） */
static ui_effect_t reader_on_action(void *ctx, ui_action_t action)
{
    (void)ctx;
    switch (action) {
    case UI_ACTION_PREV: return (ui_effect_t){ .kind = UI_EFFECT_READER_PREV };
    case UI_ACTION_NEXT: return (ui_effect_t){ .kind = UI_EFFECT_READER_NEXT };
    case UI_ACTION_CONFIRM:
    case UI_ACTION_MENU: return (ui_effect_t){ .kind = UI_EFFECT_OPEN_READER_MENU };
    case UI_ACTION_BACK: return (ui_effect_t){ .kind = UI_EFFECT_BACK };
    default: return (ui_effect_t){ .kind = UI_EFFECT_NONE };
    }
}
```

> 说明：`READER_PREV/NEXT` 是效果，不是服务调用；`app` 负责单在途合并、边界提示和把目标页请求交给 `reader_service`。屏幕绝不能直接调用 `reader_service_next_page()`。

## 4. 错误、边界与验收要点

- 所有 UI 回调运行在 app 任务；不能在其中阻塞等锁/队列/慢 I/O，不能调用 `display_present()` 之外的 display/服务 API（本表中只有 app 路由做服务调用；屏幕只返回 effects）。
- 屏幕栈容量固定（≤8），超出时为编程错误，app 应记录并拒绝压栈，不覆盖现有栈。
- 空书库、扫描中、SD 不可用、无进度、首页/末页提示、保存失败、EPUB 损坏/DRM、图片占位、字体目录为空/所选字体不可用等状态必须通过 app 状态/页面数据驱动显示，不通过屏幕自己读文件系统。DRM/坏 EPUB/无可用字体打开失败的对话框可提供“返回书库”；坏图片属于页面内容降级，不弹整本书错误框；字体预览失败保留旧页并提示。
- 所有界面文字为 1-bit 字形绘制；选中态至少通过反色/反白实现并验证在电子纸上可辨（FR-UI-002）。
- 长标题通过 `ui_text_ellipsize` 处理；列表滚动由屏幕状态维护，选中项始终在可视窗口内（FR-UI-005，P1）。
- 主循环和屏幕契约的测试：用 fake 服务驱动 `on_action → effect → 新状态 → render` 的主机测试覆盖全部 P0 导航（AC-01、AC-03、AC-08、AC-09、AC-12、AC-13、AC-14、AC-15、AC-17）；含图 `page_job` 的渲染需检查图片矩形与像素确实写入画布；字体预览/取消/确认/失败与快速连按的异步状态机需有 fake `reader_service` 单测。
