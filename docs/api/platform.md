# 平台层 API：BSP、总线、输入、存储、电源

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/platform/include/{bsp,input,storage,power}.h`。
> 相关设计：[design.md](../design.md) §4.2、§4.8；相关需求：FR-INPUT、FR-PWR、FR-BOOT、FR-LIB、NFR-MEM。

## 1. 模块职责与调用边界

平台层只负责 S3 板级资源和通用端口：SPI2 总线管理器、GPIO/按键输入、存储/VFS、MCU 唤醒/深睡。面板深睡（`enter_deep_sleep` 驱动调用）属于显示服务，不在这里重复封装。典型初始化顺序：

```c
bsp_init();                 /* SPI2 总线、板级供电默认态、GPIO、唤醒源硬件配置 */
storage_init();             /* 内部文件系统；SD 挂载失败不是致命错误 */
power_init();               /* 读取本次唤醒原因、配置按键唤醒逻辑 */
input_init();               /* 按键 GPIO/去抖状态 */
/* ... app 创建 gfx/display/library/reader 服务 ... */
```

所有路径字符串为 UTF-8；`STORAGE_PATH_MAX`（实现定义，≥256）用于接收路径的定长缓冲。平台层 API 不向调用者分配/返回内部全局可写缓冲。

## 2. BSP 与 SPI2 总线管理器（`bsp.h`）

S3 上面板和 microSD 共用 SPI2。`bsp_init()` 只初始化一次总线；驱动通过设备配置把各自 CS 注册到总线上，并用 `bsp_spi_bus_lock/unlock` 保护一个协议序列。**等待面板 BUSY 时不得持锁**；不拥有总线的代码（应用/文档/排版）不得调用这些函数。

```c
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"

/* 板级一次性初始化：引脚、SPI2 总线与管理互斥量、电源默认态。重复调用返回 ESP_ERR_INVALID_STATE。 */
esp_err_t bsp_init(void);

/* 仅在测试/受控关机使用；正常固件运行期不调用。 */
void bsp_deinit(void);

/* 在已初始化的 SPI2 总线上添加设备，等价于一次受管理的 spi_bus_add_device()。
 * cfg->spics_io_num 由设备自己指定；EPD 使用软件 CS/DC 时置 -1。 */
esp_err_t bsp_spi_bus_add_device(const spi_device_interface_config_t *cfg,
                                 spi_device_handle_t *out_dev);

/* 获取/释放总线管理器互斥量。timeout_ticks=0 表示不等待；不能嵌套持有。
 * 持锁期间禁止 vTaskDelay 等待 BUSY，也不要做 SD/文件系统长等待。 */
esp_err_t bsp_spi_bus_lock(TickType_t timeout_ticks);
void bsp_spi_bus_unlock(void);
```

| 函数 | 上下文 | 返回/说明 |
| --- | --- | --- |
| `bsp_init` | `init`（app 启动阶段） | `ESP_ERR_INVALID_STATE` 若已初始化；资源失败返回具体错误。成功后总线可用 |
| `bsp_deinit` | test/shutdown | 释放总线与 GPIO；不负责卸载上层服务 |
| `bsp_spi_bus_add_device` | `init` 或驱动初始化（同一总线已 init） | 参数为空/总线未初始化/IDF 失败 → 对应错误；设备句柄归调用者，由驱动的 deinit移除 |
| `bsp_spi_bus_lock` | `any task`（驱动） | 超时 `ESP_ERR_TIMEOUT`；成功必须配对 `bsp_spi_bus_unlock` |
| `bsp_spi_bus_unlock` | 与加锁同任务 | 未持锁时调用是编程错误；实现应断言或记录并安全返回（V1.0 约定为 assert 于调试构建） |

**移植要求**：现有 `epd_bus.c` 中 `spi_bus_initialize(SPI2_HOST, ...)`/`spi_bus_free()` 移出面板驱动，改由 BSP 管理；`epd_gdey0426t82_*` 的公共 API 和命令时序保持兼容。驱动内部可用一个 `epd_bus` 适配器，把事务映射到 `bsp_spi_bus_add_device/lock/unlock`。SD 驱动适配层同样必须使用同一管理锁。

## 3. 输入（`input.h`）

输入由 BSP 配置的去抖扫描器产生**按下沿和松开沿**；app 只把按下沿映射成导航动作。没有输入任务：app 在事件循环中每 20 ms 调 `input_scan()`。按键有效电平、GPIO、`MENU` 组合映射和去抖时间（建议 30–50 ms）由板级配置决定。

```c
typedef enum {
    INPUT_KEY_PREV = 0,   /* 上一项 / 上一页 */
    INPUT_KEY_NEXT,       /* 下一项 / 下一页 */
    INPUT_KEY_CONFIRM,    /* 确认 / 打开菜单 */
    INPUT_KEY_BACK,       /* 返回 / 关闭覆盖层 */
    INPUT_KEY_MENU,       /* 可选菜单键，可由 BSP 把某物理键或组合映射到它 */
    INPUT_KEY_MAX
} input_key_t;

typedef struct {
    input_key_t key;
    bool pressed;         /* true=去抖后的按下沿，false=松开沿 */
    uint32_t timestamp_ms;/* 单调毫秒时间戳，来自板级时钟 */
} input_event_t;

/* 配置按键 GPIO；必须在 bsp_init() 之后、启动 app 事件循环之前调用。 */
esp_err_t input_init(void);
void input_deinit(void);

/* 读取自上次扫描以来的去抖边沿事件，最多写 capacity 项，返回写入数量。
 * 仅 app 任务调用；不得在 ISR/其他任务调用。每次最多返回一项/键的边沿，容量不足时未报告事件
 * 留在内部队列供下一次扫描（不丢边沿）；events 为空且 capacity>0 时返回 0。 */
size_t input_scan(input_event_t *events, size_t capacity);
```

| 项目 | 约定 |
| --- | --- |
| 调用节拍 | app 事件循环每 20 ms 一次；`CONFIG_READER_INPUT_POLL_MS` 可调 |
| 去抖 | 状态变化在连续稳定达到去抖时间后仅报告一次；不报告原始抖动沿 |
| 长按/连发 | V1.0 输入层只报告去抖后的按下/松开沿，不做长按/自动连发；若后续需要连续翻页，由 app 基于按键的按下/松开时间戳实现并合并目标页 |
| 唤醒键 | 若按键用于 MCU 深睡唤醒，对应 GPIO 必须是 S3 支持唤醒的 RTC GPIO（由原理图确认）；`power_init()` 配置唤醒源，`input_scan()` 在首次调用时仍能读到按键稳定状态 |
| 错误 | `input_init()` 在 GPIO 配置失败时返回 ESP-IDF 错误；`input_scan()` 没有错误返回，未初始化时返回 0 并记录警告 |

## 4. 存储（`storage.h`）

`storage_init()` 挂载内部 LittleFS（`/littlefs`）并初始化 NVS（NVS 也可由 IDF 自行初始化）；随后尝试挂载 SD（`/sdcard`）。**SD 缺失不是启动失败**：`storage_init()` 仍返回 `ESP_OK`，`storage_sd_is_mounted()` 为 `false`；之后 library 服务可调用 `storage_sd_mount()` 重试。内部文件系统挂载失败才返回错误。路径约定：`/sdcard/books/`、`/sdcard/fonts/`、`/littlefs/reader/`。

```c
#define STORAGE_PATH_MAX 512

typedef enum {
    STORAGE_OPEN_READ,
    STORAGE_OPEN_WRITE,      /* 创建/截断 */
    STORAGE_OPEN_APPEND
} storage_open_mode_t;

typedef enum { STORAGE_SEEK_SET, STORAGE_SEEK_CUR, STORAGE_SEEK_END } storage_whence_t;

typedef struct storage_file storage_file_t;   /* 单使用者句柄 */
typedef struct storage_dir  storage_dir_t;

typedef struct {
    char name[256];          /* basename，UTF-8，不含路径；目录项过长时截断并由实现记录/跳过 */
    bool is_dir;
    uint64_t size;           /* 普通文件的字节数，目录为 0 */
} storage_entry_t;

esp_err_t storage_init(void);
bool storage_sd_is_mounted(void);
esp_err_t storage_sd_mount(void);     /* 重试挂载 SD；失败返回错误，不改变内部卷 */
esp_err_t storage_sd_unmount(void);   /* 必须先关闭 SD 上的文件/目录句柄，否则返回 ESP_ERR_READER_BUSY */

/* 打开顺序随机读/写文件。路径必须在已挂载卷下；成功返回句柄。 */
esp_err_t storage_open(const char *path, storage_open_mode_t mode, storage_file_t **out_file);
esp_err_t storage_read(storage_file_t *file, void *buf, size_t len, size_t *out_read);
esp_err_t storage_write(storage_file_t *file, const void *buf, size_t len, size_t *out_written);
esp_err_t storage_seek(storage_file_t *file, uint64_t offset, storage_whence_t whence);
esp_err_t storage_tell(storage_file_t *file, uint64_t *out_offset);
esp_err_t storage_size(storage_file_t *file, uint64_t *out_size);
esp_err_t storage_sync(storage_file_t *file);  /* 刷盘；原子替换/掉电协议在 library/reader 层，不在此层 */
void storage_close(storage_file_t *file);

esp_err_t storage_rename(const char *from_path, const char *to_path);
esp_err_t storage_remove(const char *path);
esp_err_t storage_mkdir(const char *path);

esp_err_t storage_dir_open(const char *path, storage_dir_t **out_dir);
/* 读取下一项：ESP_OK 且 *out_has_entry=false 表示结束；适配层跳过 "." 和 ".."。 */
esp_err_t storage_dir_next(storage_dir_t *dir, storage_entry_t *out_entry, bool *out_has_entry);
void storage_dir_close(storage_dir_t *dir);
```

| 函数/约定 | 上下文 | 说明 |
| --- | --- | --- |
| `storage_init` | `init` | 内部卷失败 → 返回 IDF 错误；SD 失败仅记录状态。重复调用返回 `ESP_ERR_INVALID_STATE` |
| `storage_sd_mount/unmount` | `library task`（或 init） | 未挂载 SD 上打开文件 → `ESP_ERR_NOT_FOUND` 或 `ESP_ERR_READER_IO`；拔出卡后的读写返回 I/O 错误，不 panic |
| `storage_open` | `any task` | 返回的 `storage_file_t*` 归调用者，必须 `storage_close()`；同一句柄不能并发访问 |
| `storage_read` | 持有该文件句柄的任务 | 短读合法：`*out_read < len` 表示到 EOF/当前可用数据；`*out_read=0` 表示 EOF。错误码 `ESP_ERR_READER_IO` |
| `storage_write` | 同上 | 成功保证写入 `len` 字节（循环处理短写）；失败返回 I/O，调用者决定重试/回滚 |
| `storage_sync` | 同上 | 把该文件缓冲刷到介质；不保证文件系统元数据全局原子，双槽/临时文件协议由上层实现 |
| `storage_rename/remove/mkdir` | `library task` 或 init 场景 | `rename` 同一文件系统内原子替换（FAT 上按实现/平台能力保证，见设计 §4.9）；目录已存在等错误透传 |
| `storage_dir_*` | `library task` | 目录句柄必须关闭；条目顺序不保证，由 library 排序；在遍历中删除条目行为未定义，V1.0 不这样做 |
| `doc_source_from_storage_file` | `reader task` | 声明在 [document.md](document.md) §2，成功调用后文件句柄归 `doc_source_t` 所有，由它的 `close()` 调 `storage_close()` |

**I/O 错误语义**：所有存储错误映射为 `ESP_ERR_READER_IO`（卷缺失可用 `ESP_ERR_NOT_FOUND` 区分）；路径过长/空指针/模式非法为 `ESP_ERR_INVALID_ARG`。写入过程中发生错误后，调用者必须关闭句柄；未提交的临时文件/损坏槽由上层清理或忽略。

## 5. 电源与唤醒（`power.h`）

`power` 只管理 MCU 的睡眠与唤醒原因；**面板深度休眠由 `display_enter_panel_sleep()` 完成**。深睡函数的成功路径不返回（唤醒后复位重启）；返回表示进入睡眠失败。

```c
typedef enum {
    POWER_WAKE_COLD_BOOT = 0,  /* 上电/复位，不是从深睡唤醒 */
    POWER_WAKE_BUTTON,         /* 由配置的按键唤醒源唤醒 */
    POWER_WAKE_TIMER,          /* 由定时器唤醒（若板级启用） */
    POWER_WAKE_OTHER
} power_wakeup_reason_t;

/* 在 bsp_init()/storage_init() 之后调用一次；读取/保存本次唤醒原因并配置软件唤醒源。 */
esp_err_t power_init(void);

/* 返回本次启动/唤醒的原因；必须在 power_init() 之后调用。 */
esp_err_t power_get_wakeup_reason(power_wakeup_reason_t *out_reason);

/* 进入 MCU 深睡：timer_wake_ms=0 表示不启用定时唤醒；已由 power_init 配置的按键唤醒源保持有效。
 * 成功不返回；进入睡眠失败返回错误（如 ESP_ERR_NOT_SUPPORTED/ESP_ERR_INVALID_STATE）。
 * 调用者负责在此之前完成面板休眠、进度 flush 和把 RTC resume record 写好。 */
esp_err_t power_enter_deep_sleep(uint32_t timer_wake_ms);

/* 可选的浅睡入口：仅当板级/固件验证过且不会破坏外设状态时使用；V1.0 默认不依赖。
 * 不可用时返回 ESP_ERR_NOT_SUPPORTED。调用者必须按返回值处理，不能假设一定睡着。 */
esp_err_t power_enter_light_sleep(uint32_t max_duration_ms);
```

| 项目 | 约定 |
| --- | --- |
| 调用上下文 | `power_init`：`init`；`power_get_wakeup_reason`：`app task` 启动阶段；`power_enter_deep_sleep`：`app task` 的 `SYSTEM_SLEEP_PREP` 最后一步；`power_enter_light_sleep`：`app task`，V1.0 不作为验收必需 |
| 唤醒源 | 按键唤醒用的 GPIO 必须是 S3 的唤醒能力引脚（见 OQ-02）；配置在 BSP/`power_init`，app 不直接写 RTC 寄存器 |
| 降级路径 | 板级不支持 MCU 深睡时，`power_enter_deep_sleep` 返回 `ESP_ERR_NOT_SUPPORTED`；app 记录并走面板休眠路径，不循环重试 |
| RTC 恢复记录 | 属于 app：放在 RTC 非初始化内存的小结构（magic/CRC、屏幕、book_id、locator 概要），由 `power_get_wakeup_reason` 区分冷/热启动；DSRAM 的 PSRAM 数据不保留假设 |
| 错误 | 参数为空/未初始化 → `ESP_ERR_INVALID_ARG`/`ESP_ERR_INVALID_STATE`；不能在没有先让面板睡、flush 进度时偷偷进入深睡 |

## 6. 最小使用序列

```c
ESP_ERROR_CHECK(bsp_init());
esp_err_t err = storage_init();                 /* 内部卷失败才致命 */
if (err != ESP_OK) { /* 进入 boot 错误路径 */ }

ESP_ERROR_CHECK(power_init());
power_wakeup_reason_t wake = POWER_WAKE_COLD_BOOT;
ESP_ERROR_CHECK(power_get_wakeup_reason(&wake));
ESP_ERROR_CHECK(input_init());

/* app 主循环每 20 ms: */
input_event_t ev[4];
size_t n = input_scan(ev, sizeof(ev) / sizeof(ev[0]));
/* 只处理 pressed==true 的事件，映射为 ui_action_t 并投递 app 队列 */

/* 系统休眠最后阶段（app 已完成 display 面板休眠、library flush）： */
if (wake_supported_by_board) {
    esp_err_t sleep_err = power_enter_deep_sleep(0);
    /* 成功不返回；返回错误则保持 awake 降级并记录 */
}
```
