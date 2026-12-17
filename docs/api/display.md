# 显示 API：显示服务、PRESENT、刷新策略与基线

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/display/include/display.h`。
> 相关设计：[design.md](../design.md) §4.3；相关需求：FR-DISP-001–008、FR-PWR-001、FR-READ-004、NFR-PERF-002。
> 依赖：`gfx.h`（画布/脏区/原生帧）、`epd_gdey0426t82.h`（现有底层驱动）。

## 1. 职责与不变量

`display_service` 在自己的任务中运行，独占 `epd_gdey0426t82` 句柄、局部刷新基线与计数、窗口 scratch（8,000 B）和面板睡眠状态。上层只给“意图”（`hint`），不指定底层模式/命令。

不变量：

1. 任意时刻只接受一个在途 PRESENT；对应 `gfx_canvas_t*` 在 PRESENT 成功返回后到 `DISPLAY_DONE` 回调期间归 display 任务所有。app 此时不得画该画布。
2. 每个**已接受**的 PRESENT 恰好产生一次 `DISPLAY_DONE` 回调（成功、超时、重试成功或失败都算）；`display_present()` 直接返回错误时不产生回调，画布仍归调用者。
3. 只有 `BASELINE_READY` 才允许把窗口写进局部刷新路径；基线无效时由显示服务建立基线或改用整屏。
4. 面板深睡/醒来/重新初始化、快刷之后都视为基线失效；唤醒后第一次显示必须整屏刷新。
5. 驱动调用只在 display 任务发生；BUSY 等待期间不得持 SPI2 总线锁。

## 2. 类型与回调

```c
#include "gfx.h"
#include "epd_gdey0426t82.h"
#include "freertos/FreeRTOS.h"

typedef struct display_service display_service_t;

typedef enum {
    DISPLAY_HINT_CONTENT = 0, /* 整页/内容变化：翻页、改版式、切换屏幕（可含文字与图片） */
    DISPLAY_HINT_OVERLAY,     /* 覆盖层/小区域变化：菜单、选中项、对话框 */
    DISPLAY_HINT_FORCE_CLEAN  /* 明确要求清除残影的整屏全刷 */
} display_refresh_hint_t;

typedef enum {
    DISPLAY_MODE_FULL = 0,    /* prepare_full_refresh + load_base_map(canvas) */
    DISPLAY_MODE_FAST,        /* prepare_fast_refresh + display_fast(canvas) */
    DISPLAY_MODE_PARTIAL      /* 基线上的 window write + refresh_partial */
} display_refresh_mode_t;

typedef enum {
    DISPLAY_STATE_NO_BASELINE = 0, /* 已初始化、无可用局部基线 */
    DISPLAY_STATE_BASELINE_READY,  /* 上一次 FULL 建立了有效基线，可局部刷新 */
    DISPLAY_STATE_ASLEEP,          /* 面板处于 driver deep sleep，基线无效、下次强制 FULL */
    DISPLAY_STATE_FAULT            /* 上一次刷新失败/超时，下次以强制 FULL 再试 */
} display_state_t;

typedef struct {
    uint32_t sequence;              /* 原样回传 display_present() 的序号 */
    esp_err_t status;               /* 最终结果：ESP_OK 或驱动/超时/内部错误 */
    display_refresh_mode_t mode_used; /* 最后一次尝试/成功使用的模式；失败时为最后尝试的模式 */
    bool retried;                   /* 是否发生过“重初始化 + 重画一次”的内部重试 */
} display_done_event_t;

typedef void (*display_done_cb_t)(const display_done_event_t *event, void *user_ctx);

typedef struct {
    epd_gdey0426t82_config_t epd_config; /* 板级引脚/SPI 时钟/BUSY 超时等，按值复制 */
    uint8_t fast_budget;                 /* 1..255：连续 FAST 页数上限，达到后下一次 CONTENT 走 FULL */
    uint8_t partial_budget;              /* 1..255：同一基线上的局部更新次数上限 */
    uint32_t idle_sleep_ms;              /* 0=禁用自动面板休眠；否则 >=1000，显示任务空闲后进入面板深睡 */
} display_config_t;
```

字段约束：`fast_budget`/`partial_budget` 为 0 或 `idle_sleep_ms` 在 `(0,1000)` 中时 `display_service_create()` 返回 `ESP_ERR_INVALID_ARG`。预算默认值由板级配置/M0 实验确定（OQ-06），API 不写死数值。`epd_config` 中的 `busy_timeout_ms` 仍是单次 BUSY 超时，默认与现有驱动一致。

“整屏覆盖率阈值”“单次最多窗口数”等只影响性能与窗口拆分的启发式是显示服务内部常量，不属于调用者契约，也不得改变最终画布像素；实现可在 M0 实测后调整并通过 fake 单测固定下来。

## 3. 公开函数

```c
/* 创建显示服务：初始化 epd、创建任务与内部配置；out 在成功时返回句柄。
 * 上下文：init / app task 启动阶段（任务尚未开始 PRESENT）。done_cb 必填。 */
esp_err_t display_service_create(const display_config_t *config,
                                 display_done_cb_t done_cb, void *user_ctx,
                                 display_service_t **out_service);

/* 提交一个完整目标画面。上下文：app task。
 * hint 只是意图，最终刷新模式由显示服务策略决定。 */
esp_err_t display_present(display_service_t *service, gfx_canvas_t *canvas,
                          display_refresh_hint_t hint, uint32_t sequence);

/* 显式让面板进入 deep sleep（系统休眠流程用）。上下文：app task。
 * 要求当前没有在途 PRESENT（画布在调用者手里）；若已在 ASLEEP 直接返回 ESP_OK（幂等）。
 * timeout_ticks 是等待显示任务处理该同步命令的时间；超时返回 ESP_ERR_TIMEOUT。 */
esp_err_t display_enter_panel_sleep(display_service_t *service, TickType_t timeout_ticks);

/* 线程安全读取状态快照（诊断/测试）；不改变状态。上下文：any task（非 ISR）。 */
esp_err_t display_get_state(const display_service_t *service, display_state_t *out_state);

/* 停止显示服务：仅当没有在途 PRESENT；先把面板置深睡，再释放 epd 句柄与任务资源。
 * 上下文：app 关机/test；成功返回后句柄失效。 */
esp_err_t display_service_destroy(display_service_t *service);
```

### 3.1 `display_present()` 契约

| 项目 | 约定 |
| --- | --- |
| 前置条件 | `service` 有效；`canvas` 是当前 `gfx` 单例且归调用者所有；当前没有在途 PRESENT；不能是回调任务把同一个 service 重入 |
| 脏区要求 | canvas 上必须有非空脏区或 FULL 标志；`FORCE_CLEAN` 可以不依赖脏区但仍要求 canvas 含完整当前画面。无任何变化且不是 `FORCE_CLEAN` → `ESP_ERR_INVALID_STATE`，画布仍归调用者 |
| 立刻失败 | 空句柄/空画布/非法 hint → `ESP_ERR_INVALID_ARG`；已有在途 PRESENT → `ESP_ERR_INVALID_STATE`；显示任务命令队列满 → `ESP_ERR_READER_BUSY`。失败时不转交画布、不回调 |
| 成功后 | 函数返回 `ESP_OK` 时画布所有权已转给显示服务；调用者不能再调用 `gfx_*` 写操作，直到 done 回调归还。显示服务异步执行并始终回调一次 |
| 回调线程 | `display_done_cb_t` 在 display 任务上下文调用；不能阻塞等 app，不能调用 `display_present/destroy`；典型实现是把 `display_done_event_t` 复制投递到 app 事件队列 |
| 模式选择 | 按 §4 策略；hint 和脏区只是输入。`mode_used` 报告实际最后使用的模式；`retried=true` 表示发生过一次内部重试 |
| 错误结果 | 驱动 BUSY 超时/错误先做最多一次内部重初始化+FULL 重试；最终失败时 `status != ESP_OK`，画布仍必须通过该次回调归还 |
| 过期序号 | `sequence` 由调用者定义、原样回传；显示服务不负责丢弃旧序号，合并/丢弃规则在 app 的状态机中 |

`display_service_create()` 之后第一次 `display_present()` 无论 hint 为何都以 `FULL` 执行（`force_full_next=true`）。`display_enter_panel_sleep()` 之后下一次 PRESENT 同样先 FULL。

### 3.2 `display_enter_panel_sleep()` 契约

- 仅 `app task` 调用；要求没有在途 PRESENT（`ESP_ERR_READER_BUSY` 若仍在途），不能持有画布给显示任务。成功后面板处于 deep sleep、状态 `ASLEEP`、局部基线无效、`force_full_next=true`。
- 若自动空闲休眠已经让面板进入 `ASLEEP`，再调用直接返回 `ESP_OK`（不重复发深度休眠命令再由驱动等 100 ms）。若显示服务处于 `FAULT`，尝试重新初始化并进入睡眠；失败返回错误并保持 FAULT，由 app 提示。
- 成功返回不等于 MCU 已经深睡；MCU 睡眠由调用者随后调用 `power_enter_deep_sleep()` 完成（或使用降级路径）。

### 3.3 其他函数

- `display_service_create()`：初始化 EPD（失败则返回对应错误且不创建任务）、分配窗口 scratch（失败 `ESP_ERR_NO_MEM`）、启动 display 任务并建立内部队列。同一时刻只允许一个 display 实例；第二个返回 `ESP_ERR_INVALID_STATE`。`out_service` 仅在成功时有效。
- `display_get_state()`：`any task` 线程安全快照；返回 `ESP_ERR_INVALID_ARG` 于空参数。`ASLEEP` 状态下 app 仍可调用 `display_present()`，服务会先重新 `prepare_full_refresh` 再 FULL，无需单独的 `display_wake()`。
- `display_service_destroy()`：有在途 PRESENT 返回 `ESP_ERR_READER_BUSY`；否则发送停止命令，等待 display 任务结束，先确保面板 deep sleep（失败只记录但继续释放资源）再 `epd_gdey0426t82_deinit()`。只在关机/test 使用。

## 4. 刷新策略（服务内部实现，必须单测）

输入：`hint`、状态机的状态、`fast_count`、`partial_count`、`fast_budget`、`partial_budget`、`force_full_next`、脏区是否整屏/溢出。输出：本次使用的模式与状态/计数更新。`gfx_damage_take()` 在 display 任务拿到令牌后调用；如果返回 FULL/溢出或 hint=FORCE_CLEAN，直接按整屏处理。

规则（按优先级）：

1. `force_full_next == true` 或 `hint == DISPLAY_HINT_FORCE_CLEAN` → `FULL`（用 `prepare_full_refresh + load_base_map(canvas 原生帧)`）；成功后 `fast_count=0`、`partial_count=0`、`force_full_next=false`，基线 READY。
2. `hint == CONTENT`：始终按整屏全帧更新。若 `fast_count >= fast_budget` → `FULL`；否则 → `FAST`（脏区覆盖整屏是正常情况，不因此强制全刷）。`FAST` 成功后：`fast_count++`、`partial_count=0`、基线 `NO_BASELINE`（`force_full_next` 保持 false）。
3. `hint == OVERLAY`：
   - 如果脏区是整屏/溢出、或脏区覆盖面积达到策略的整屏阈值 → `FULL`；
   - 否则若状态 `BASELINE_READY` 且 `partial_count < partial_budget` → `PARTIAL`（`partial_count++`，基线保持 READY）；
   - 否则（无基线或局部预算用尽）→ `FULL`（建立基线：`load_base_map` 写两块 RAM 并全刷），成功后重置计数、基线 READY。
4. `FULL` 成功后 `fast_count=0, partial_count=0`；`FAST` 成功后 `partial_count=0`，`fast_count++`。任一模式失败按 §4.1 处理。
5. 队列为空且经过 `idle_sleep_ms`（>0）无 PRESENT → 显示任务自行调用 `epd_gdey0426t82_enter_deep_sleep()` → 状态 ASLEEP、`force_full_next=true`、基线 NO_BASELINE。自动休眠失败记录日志并进入 FAULT（下一次 PRESENT 强制 FULL 重试）。`idle_sleep_ms==0` 时不自动睡，只能由 `display_enter_panel_sleep()` 显式睡。

**窗口生成**：把 `gfx_damage_take()` 返回的逻辑矩形逐个经 gfx 映射为原生矩形（不要用 UI 坐标直接当原生坐标），再在原生坐标中按 x 对齐到 8 像素边界并扩大宽度到 8 的倍数、裁剪到 `[0,800)×[0,480)`。空矩形丢弃；若只剩空/全部不可用，按整屏走。局部窗口必须满足现有驱动 `write_partial_window()` 的 `x_end < 800`、`y_end < 480`、`width%8==0`。窗口高度由 8,000 B 的 scratch 容量限制；过高的窗口拆成多个高不超过上限的窗口，写完所有窗口后才调用一次 `refresh_partial()`。同一窗口内 bitmap 数据按原生行顺序连续打包；每写一个窗口可复用 scratch（SPI 发送完成后才返回）。

**状态迁移补充**：

```text
NO_BASELINE  --FULL/FAST(成功)--> NO_BASELINE 或 BASELINE_READY（FAST 仍为 NO_BASELINE）
BASELINE_READY --PARTIAL(预算内)--> BASELINE_READY
BASELINE_READY --PARTIAL(预算用尽后下一次)--> FULL → BASELINE_READY
BASELINE_READY --FAST--> NO_BASELINE
任何已初始化 --enter_panel_sleep/自动空闲睡--> ASLEEP --下一次 PRESENT--> 先重新 prepare/FULL
任何已初始化 --驱动错误/超时--> FAULT --下一次 PRESENT(force_full)--> FULL 成功则清 FAULT
```

`load_base_map()` 写 0x24/0x26 后全刷在当前驱动中已存在；M0 必须确认它与 `display_full()` 的画面等价以及多窗口局部序列可重复工作（FR-DISP-002/007）。如果某批面板不能使用“FULL=load_base_map 建立基线”的语义，必须回到设计评审修订本节策略和 API 文档，再按新契约实现；不得在显示服务内部悄悄走不符合本契约的降级路径。

### 4.1 错误与重试细节

- 每次显示任务调用驱动前捕获 `esp_err_t`。第一次失败（含 BUSY `ESP_ERR_TIMEOUT`）→ 重新走驱动初始化（`epd_gdey0426t82_deinit`/`init`，按当前驱动可用路径），重置基线与计数，再对**同一目标内容**强制 FULL 重画一次；成功后回调 `status=ESP_OK, retried=true`，模式记为 `FULL`。
- 重试仍失败，或重初始化失败：状态置 `FAULT`，`force_full_next=true`、基线失效、计数清零；记录错误并回调 `status=失败码, retried=true`（若已经尝试重试）并归还画布。下一次 PRESENT 仍允许进入，并继续强制 FULL（相当于新的尝试）；不能无限循环在同一 PRESENT 中。
- 不把握手错误/队列错误混入驱动错误重试；`display_present()` 的同步参数/状态错误直接返回给调用者。回调中的错误是最终结果，app 映射为 UI 提示并提供返回/重试。

## 5. 使用示例

```c
/* 启动阶段（app） */
gfx_canvas_t *canvas = NULL;
ESP_ERROR_CHECK(gfx_create_canvas(&canvas));

display_config_t cfg = {
    .epd_config = board_epd_cfg,     /* 由 BSP/Kconfig 填好的现有驱动配置 */
    .fast_budget = board_cfg.fast_budget,
    .partial_budget = board_cfg.partial_budget,
    .idle_sleep_ms = board_cfg.idle_sleep_ms,
};
display_service_t *display = NULL;
ESP_ERROR_CHECK(display_service_create(&cfg, app_on_display_done, &app_ctx, &display));

/* app 绘制完一帧目标状态后（整页翻页） */
gfx_damage_mark_full(canvas);
esp_err_t err = display_present(display, canvas, DISPLAY_HINT_CONTENT, ++app.seq);
if (err != ESP_OK) {
    /* 画布仍归 app；按错误类型提示/重试，不要假装已经提交 */
} else {
    app.canvas_owner = APP_CANVAS_DISPLAY; /* 等待回调 */
}

/* display 任务（由 display_service 内部调用 done_cb） */
void app_on_display_done(const display_done_event_t *done, void *ctx) {
    app_event_t ev = { .type = APP_EVT_DISPLAY_DONE, .u.display = *done };
    /* 非阻塞/有界地投递到 app 队列；不要在回调里调用 display_present() */
}
```

`app` 收到 `DISPLAY_DONE` 后重新获得画布写权限；若 `render_pending`，用最新状态重画并提交下一序号。整页翻页路径应传入完整的新页面画布并 `hint=CONTENT`；菜单/选中项变化提交脏区与 `hint=OVERLAY`；清除残影用 `FORCE_CLEAN`。
