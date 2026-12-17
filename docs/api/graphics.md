# 图形 API：画布、1-bit 绘制与脏矩形

> 状态：v1.2 目标接口，尚未实现。目标头文件：`components/gfx/include/gfx.h`。
> 相关设计：[design.md](../design.md) §4.3.1、§4.3.2、§4.10；相关需求：FR-UI-002、FR-DISP-006、FR-LAYOUT-005。

## 1. 画布与像素约定

- **唯一** `gfx_canvas_t` 实例，48,000 B 原生帧缓冲固定在内部 SRAM；配置不提供第二块画布。
- 逻辑画布：`480×800`，原点在左上，x 向右、y 向下；所有公开绘制函数使用逻辑坐标。逻辑矩形为半开 `[x, x+width) × [y, y+height)`，`width==0 || height==0` 是空操作。越过逻辑边界的部分被裁剪。
- 原生帧（只给显示服务/测试用）：`800×480`，行优先，每行 100 B（`GFX_NATIVE_STRIDE`），**1=白、0=黑**，MSB 在左；共 48,000 B。逻辑坐标到原生坐标的固定旋转/翻转映射只在 `gfx.c` 内实现，外部不得自行按 `y*100 + x/8` 解释原生帧。
- 位图掩码（字形、书内 1-bit 图片、图标等）：`1=墨/前景、0=背景`，MSB 在左、每行按字节对齐；`gfx_blit_mask()` 把 1 的像素写成 `ink_color`，0 的像素不改变画布（透明背景）。这样同一份字形/图片掩码可以黑底反白或白底黑字复用；图片在排版阶段已转成 1-bit 掩码。
- 本模块不做文本排版、字体查找、电子纸刷新；屏幕/页渲染器用字形掩码叠到画布上，刷新由 [display.md](display.md) 负责。

```c
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define GFX_LOGICAL_WIDTH   480
#define GFX_LOGICAL_HEIGHT  800
#define GFX_NATIVE_WIDTH    800
#define GFX_NATIVE_HEIGHT   480
#define GFX_NATIVE_STRIDE   100
#define GFX_NATIVE_FRAME_BYTES (GFX_NATIVE_WIDTH * GFX_NATIVE_HEIGHT / 8) /* 48000 */
#define GFX_DAMAGE_MAX_RECTS 16

typedef enum {
    GFX_COLOR_BLACK = 0,  /* 逻辑颜色；写入原生帧时对应 bit 0 */
    GFX_COLOR_WHITE = 1   /* 写入原生帧时对应 bit 1 */
} gfx_color_t;

typedef struct {
    uint16_t x, y;          /* 逻辑坐标，左上 */
    uint16_t width, height; /* 像素；0 表示空矩形 */
} gfx_rect_t;

typedef struct {
    uint16_t width, height; /* 掩码像素尺寸，>0 */
    uint8_t bitmap_stride;  /* 每行字节数，>= (width+7)/8 */
    const uint8_t *bitmap;  /* 1=墨，0=透明；MSB 在左；不能为 NULL */
} gfx_mask_t;

typedef struct gfx_canvas gfx_canvas_t; /* 不透明；内部含 48,000 B 原生帧 + 脏区状态 */
```

## 2. 生命周期和调用上下文

| 函数 | 上下文 | 说明 |
| --- | --- | --- |
| `gfx_create_canvas()` | `init` / `app task` 启动阶段 | 创建唯一的画布并一次性分配内部 SRAM 帧缓冲与脏区状态；已有实例时返回 `ESP_ERR_INVALID_STATE`；内存不足返回 `ESP_ERR_NO_MEM` |
| `gfx_destroy_canvas()` | 关机/test | 只能在画布属于 app 且显示服务已停止后调用；之后指针无效 |
| 绘制函数 | `app task`（持有画布令牌时） | 不得在 display 任务或回调中调用；也不得与 PRESENT 并发 |
| `gfx_damage_clear/mark_full/take` | `app task`（clear/mark）；`display task`（take，持令牌时） | 见 §4 |
| `gfx_native_frame()` | `display task`（持令牌时）、测试 | 返回只读原生帧指针，调用者不得写/释放；指针在画布销毁前有效 |

```c
esp_err_t gfx_create_canvas(gfx_canvas_t **out_canvas);
void gfx_destroy_canvas(gfx_canvas_t *canvas);

/* 整屏清为指定颜色。会裁剪到逻辑画布，并把整屏加入脏区（等价于标 FULL）。 */
void gfx_clear(gfx_canvas_t *canvas, gfx_color_t color);

/* 绘制/反色；自动裁剪并累计受影响区域的脏矩形。无效矩形（宽高为 0）为空操作。 */
void gfx_fill_rect(gfx_canvas_t *canvas, gfx_rect_t rect, gfx_color_t color);
void gfx_invert_rect(gfx_canvas_t *canvas, gfx_rect_t rect);

/* 把 1-bit 掩码贴到逻辑坐标 (x,y)，1 的像素涂成 ink_color，0 的像素保持画布不变。
 * 支持部分越界/旋转映射；越界部分裁剪。mask 无效/stride 不足返回 ESP_ERR_INVALID_ARG。 */
esp_err_t gfx_blit_mask(gfx_canvas_t *canvas, uint16_t x, uint16_t y,
                        const gfx_mask_t *mask, gfx_color_t ink_color);

/* 只读访问原生帧：成功时 *out_len=GFX_NATIVE_FRAME_BYTES，返回内部指针。
 * 仅 display 任务在持有画布所有权时调用；不得保留指针到画布归还之后。 */
const uint8_t *gfx_native_frame(const gfx_canvas_t *canvas, size_t *out_len);
```

### 坐标/像素验收（M0 必须先锁定）

1. 画一个四角/四边非对称标记和一条单像素竖线/横线，`gfx_native_frame()` 的位图与上屏图案逐像素核对。
2. 绘制字形掩码 `1=墨`：白底 `ink_color=BLACK` 得到黑色字形；黑底 `ink_color=WHITE` 得到白色反白字形；0 像素不能被写成前景（透明，不是反色）。
3. 逻辑矩形在边缘被裁剪后，不能写到相邻行/像素、不能越界原生帧。
4. 映射实现变更必须提升图形几何版本并重跑上屏测试；其他模块不得依赖原生帧的手算坐标。

## 3. 绘制函数语义

- **裁剪**：先在逻辑坐标与 `[0,480)×[0,800)` 求交，再通过内部固定映射写入原生帧。`x/y/width/height` 均为 `uint16_t`，不会溢出到负坐标；API 不定义“负坐标部分可见”的语义，调用者自行保证传入期望的可见区域。
- **脏区记录**：每个实际绘制/反色的裁剪后逻辑矩形自动加入 dirty 集合。`gfx_clear()` 把整屏加入。多次绘制重叠/相邻的矩形应合并，不能每画一个字形就产生一个脏区条目。
- **错误约定**：`gfx_blit_mask` 在 `canvas==NULL`、`mask==NULL`、`mask->bitmap==NULL`、`mask->width==0||mask->height==0`、`mask->bitmap_stride < (width+7)/8` 时返回 `ESP_ERR_INVALID_ARG`，不修改画布/脏区。其它绘制函数遇到空指针或空尺寸是未定义调用（实现应断言/记录，不写内存）；调用者必须传有效句柄和矩形。越界矩形按本条规定裁剪，不算错误。
- `gfx_blit_mask` 写入成功后应记录覆盖的非透明像素包围盒或整个裁剪后的掩码矩形（保守记录整个矩形即可）；不要求逐像素最小脏区。

## 4. 脏矩形 API 与所有权

`gfx_canvas_t` 内部的 dirty 状态随画布所有权一起转移：app 绘制产生 dirty；PRESENT 成功后 display 任务在持令牌时 `gfx_damage_take()` 取走并清空；done 回调归还画布后 app 再开始下一帧。display 任务不会在 app 绘制期间读 dirty 集合。

```c
/* 丢弃当前所有脏区记录（不清像素）。app 开始绘制一帧目标画面前调用。 */
void gfx_damage_clear(gfx_canvas_t *canvas);

/* 标记整屏需要刷新：常用于整页翻页、屏幕切换、布局变化或对话导致的整屏重绘。 */
void gfx_damage_mark_full(gfx_canvas_t *canvas);

/* display 任务持令牌子时调用：取出至多 capacity 个合并后的逻辑脏矩形并把内部记录清空。
 * *out_full 为 true 表示整屏/脏区溢出/超过上限，调用者应忽略返回的矩形并走整屏模式。
 * 返回写入 out_rects 的数量（0..capacity）；capacity 为 0 时仍会正确设置 out_full 并清空记录。
 * out_rects 可为 NULL 仅当 capacity==0。必须在调用时持有画布令牌；不能与 app 绘制并发。 */
size_t gfx_damage_take(gfx_canvas_t *canvas, gfx_rect_t *out_rects, size_t capacity,
                       bool *out_full);
```

- 脏区记录在逻辑坐标中保存；转换成原生窗口、8 像素 x 对齐和宽度倍数扩展由显示服务负责（见 [display.md](display.md) §3），`gfx` 不处理原生对齐。
- 如果 app 调用 `gfx_clear()` 清屏，dirty 集合直接标 FULL，避免逐像素/逐块积累。整屏内容更新时，app 仍应调用 `gfx_damage_mark_full()` 明确意图，即使没有清屏。
- `gfx_damage_take()` 之后内部集合为空；display 任务若还需要原矩形进行布局，应先在自己的栈/小数组保存（上限 `GFX_DAMAGE_MAX_RECTS`），不得让 app 再访问旧脏区。
- 没有“隐式局部刷新”的钩子：`gfx` 不知道电子纸和刷新预算；它只产生准确的脏矩形供 display 策略使用。

## 5. 最小调用示例

```c
/* app 任务，已持有画布令牌 */
gfx_damage_clear(canvas);
gfx_clear(canvas, GFX_COLOR_WHITE);            /* 或只重画局部，不清屏 */

gfx_fill_rect(canvas, (gfx_rect_t){.x = 0, .y = 0, .width = 480, .height = 40},
              GFX_COLOR_BLACK);
/* 用反白字绘制标题：传 ink_color=WHITE 的字形掩码 */

/* 整屏翻页/版式变化： */
gfx_damage_mark_full(canvas);

/* display 任务，收到画布令牌后： */
gfx_rect_t dirty[GFX_DAMAGE_MAX_RECTS];
bool full = false;
size_t n = gfx_damage_take(canvas, dirty, GFX_DAMAGE_MAX_RECTS, &full);
```
