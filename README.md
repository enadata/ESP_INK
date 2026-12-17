# GDEY0426T82 / ESP32-C3 ESP-IDF Demo

本项目把 `C:\workspace\deepseek_tools\GDEY0426T82_Arduino` 中的 Arduino demo
移植成了原生 ESP-IDF 工程，目标芯片为 **ESP32-C3**。驱动使用 ESP-IDF 的
`spi_master` 和 `gpio`，运行 GDEY0426T82（480 x 800）电子墨水屏的完整刷新流程：
清屏 -> 全刷 -> 快刷 -> 基图与时钟局部刷新 -> 清屏。

## 已使用的环境

| 项目 | 值 |
| --- | --- |
| ESP-IDF | **v5.4.0**，`/home/demo/workspace_govee/esp-idf-govee-p4` |
| IDF Python 环境 | `/home/demo/.espressif/python_env/idf5.4_py3.11_env`（Python 3.11.15） |
| 编译器 | `riscv32-esp-elf-gcc` 14.2.0 |
| Target | `esp32c3` |
| 应用镜像 | `build/esp32c3_gdey0426t82_demo.bin`，366,448 字节（`0x59770`） |
| 合并镜像 | `build/esp32c3_gdey0426t82_demo_merged.bin`，431,984 字节（`0x69770`） |

> 当前 shell 默认的 `/usr/bin/python3` 是 3.12，和已安装的 IDF venv（3.11）不匹配。
> `scripts/build.sh` 会自动把环境中已安装的 Python 3.11.15 放到 `PATH` 最前面，
> 然后加载 IDF v5.4.0 的 `export.sh`。

## 软件架构

下面描述的是当前 demo 的实际分层。当前仓库代码仍是 ESP32-C3 demo；改用 ESP32-S3 后的目标文档（原生 EPUB/TXT、书内图片显示、TTF/OTF 动态字体与实时切换）已拆分为[需求文档](docs/requirements.md)、[设计文档](docs/design.md)和 [API 文档](docs/api/README.md)，总入口见 [docs/README.md](docs/README.md)。

```text
app_main (main/main.c)
   │  板级配置：从 Kconfig 读取 GPIO / SPI 参数
   ▼
epd_demo_run (main/epd_demo.c)
   │  业务层：demo 刷新流程、时钟窗口排版、延时
   ├──► epd_demo_images.c            位图资源层（只读数据）
   ▼
epd_gdey0426t82_* (components/epd_gdey0426t82)
   │  面板驱动层：SSD1683 命令、刷新模式、窗口校验、状态句柄
   ▼
epd_bus_*（组件私有 epd_bus.c）
   │  传输层：ESP32-C3 SPI2_HOST + GPIO + BUSY 轮询 + 复位时序
   ▼
ESP-IDF spi_master / gpio 驱动
```

- **组件边界**：`components/epd_gdey0426t82` 是不依赖 demo 的可复用组件，只通过
  `epd_gdey0426t82_config_t` 接收引脚和时序参数；`main` 只负责板级配置、demo
  业务和资源数据。
- **句柄式 API**：`epd_gdey0426t82_init()` 分配并返回不透明句柄
  `epd_gdey0426t82_handle_t`，所有操作都显式传入句柄，`deinit()` 释放 SPI 设备和
  总线资源。
- **错误处理**：驱动和 demo 的 API 统一返回 `esp_err_t`，错误通过
  `ESP_RETURN_ON_ERROR` 向上传播；BUSY 超时返回 `ESP_ERR_TIMEOUT`，不会再继续
  发送后续命令。
- **资源独立**：位图在 `main/assets/epd_demo_images.c` 中定义，声明在
  `epd_demo_images.h`，不再被多个编译单元重复包含。

## 接线（默认配置）

Arduino demo 的注释写的是 `SCK--GPIO23 / SDIN--GPIO18`，但 ESP32-C3 没有 GPIO23，
所以这里改用 ESP32-C3 FSPI 的 IO_MUX 引脚，并保留软件控制的 CS（与原 demo 一样，
每个字节翻转一次 CS）：

| 屏幕引脚 | 功能 | ESP32-C3 GPIO（默认） | 说明 |
| --- | --- | --- | --- |
| VCC | 供电 | 3.3V | 必须使用 3.3V 逻辑；与屏的 VCC 相连 |
| GND | 地 | GND | 与 ESP32-C3 共地 |
| SCLK / SCL | SPI 时钟 | **GPIO6** | FSPI IO_MUX 时钟引脚 |
| SDI / SDA | SPI MOSI | **GPIO7** | FSPI IO_MUX 数据输出 |
| CS | 片选 | **GPIO10** | 输出，低有效，由 `epd_bus_write_byte()` 控制 |
| D/C | 命令/数据 | **GPIO4** | 输出，0 = 命令，1 = 数据 |
| RES / RST | 复位 | **GPIO3** | 输出，低有效 |
| BUSY | 忙状态 | **GPIO5** | 输入（内部上拉），高 = 忙，低 = 就绪 |

以上 6 个 GPIO 都可以通过 `idf.py menuconfig` ->
`GDEY0426T82 E-Paper Demo` 修改，然后重新编译即可。默认值避开了 ESP32-C3 的
Strapping 引脚（GPIO2/8/9）和默认 UART 控制台（GPIO20/21）。

如果你手上的 ESP32-C3 模组/底板已经固定了屏幕排线，请按实际原理图把引脚改成
对应的 GPIO。

## 编译

在当前工程目录执行：

```bash
cd /home/demo/workspace_govee/ESP_INK
./scripts/build.sh
```

`./scripts/build.sh` 等价于 `./scripts/build.sh build`，也可以透传任意 `idf.py`
子命令，例如 `./scripts/build.sh menuconfig`、
`./scripts/build.sh -p /dev/ttyUSB0 flash monitor`。

如果 IDF 安装路径不同，可以覆盖 `IDF_DIR`：

```bash
IDF_DIR=/path/to/esp-idf ./scripts/build.sh build
```

手动加载环境并编译的命令如下：

```bash
export PATH="$HOME/.pyenv/versions/3.11.15/bin:$PATH"
source "$HOME/workspace_govee/esp-idf-govee-p4/export.sh"
cd /home/demo/workspace_govee/ESP_INK

idf.py set-target esp32c3   # 工程已带 sdkconfig；从零配置时需要
idf.py build
```

`sdkconfig.defaults` 中已经写入 `CONFIG_IDF_TARGET="esp32c3"`，并设置
FreeRTOS tick = 1000 Hz、4 MB flash、3 MB factory 分区以及默认的屏引脚配置。
即使删除 `sdkconfig` 后直接 `idf.py build`，也会自动选择 `esp32c3` target。

编译输出：

- `build/esp32c3_gdey0426t82_demo.bin` — 应用镜像
- `build/bootloader/bootloader.bin` — bootloader
- `build/partition_table/partition-table.bin` — 分区表
- `build/flash_args` — `esptool.py` 的烧录参数文件
- `build/esp32c3_gdey0426t82_demo.elf` — ELF（可用于地址分析和反汇编）

## 烧录 / 监视

当前环境没有检测到 `/dev/ttyUSB*` 或 `/dev/ttyACM*` 串口设备，因此只完成了编译，
没有实际烧录和上屏验证。接上 ESP32-C3 后执行：

```bash
./scripts/build.sh -p /dev/ttyUSB0 flash monitor
```

把端口换成实际设备（有些 ESP32-C3 板使用 `/dev/ttyACM0`）。如果使用外部 USB
转串口工具，注意 TX/RX 交叉并共地；如果通过芯片自带的 USB-Serial-JTAG 烧录，
请使用 `esptool.py` 的相应端口。

### 使用 Windows 的 Espressif Flash Download Tool 烧录

可以烧录。推荐使用已经合并好的单文件镜像：

```bash
./scripts/build.sh merge-bin -o esp32c3_gdey0426t82_demo_merged.bin
```

输出为 `build/esp32c3_gdey0426t82_demo_merged.bin`（431,984 字节）；它已经包含
bootloader、分区表和应用。在 Flash Download Tool 中：

1. ChipType 选择 **ESP32-C3**
2. 添加 `esp32c3_gdey0426t82_demo_merged.bin`，地址填写 **0x0**
3. SPI SPEED 选择 **80MHz**，SPI MODE 选择 **DIO**，FLASH SIZE 选择 **32Mbit**
   （4 MB；工程按 4 MB 模组配置）
4. 选择实际 COM 口和波特率（如 460800），点击 START；建议勾选 `DoNotChgBin`，
   或保证上面的 SPI 参数与镜像内的 DIO/80MHz/4MB 配置一致
5. 烧录完成后复位/重新上电，即可在 115200 波特率下查看日志

也可以不用合并镜像，在 Flash Download Tool 中分别添加三个文件：

| 文件（相对 `build/`） | 烧录地址 |
| --- | --- |
| `bootloader/bootloader.bin` | `0x0` |
| `partition_table/partition-table.bin` | `0x8000` |
| `esp32c3_gdey0426t82_demo.bin` | `0x10000` |

不能只把应用文件 `esp32c3_gdey0426t82_demo.bin` 放在 `0x0` 烧录，那样缺少
bootloader 和分区表，芯片无法启动。三个文件或合并镜像必须放在正确的偏移地址。

## Demo 流程

`app_main()` 对应原 Arduino 的 `setup()` + 一次 `loop()`，顺序与原 demo 一致：

1. `epd_gdey0426t82_prepare_full_refresh()` +
   `epd_gdey0426t82_clear_white()` + `epd_gdey0426t82_enter_deep_sleep()`，等待 2 s
2. `prepare_full_refresh()` + `display_full(epd_demo_full_image)` + `enter_deep_sleep()`，等待 2 s
3. `prepare_fast_refresh()` + `display_fast(epd_demo_fast_image)` + `enter_deep_sleep()`，等待 2 s
4. 部分刷新：
   - `prepare_full_refresh()` + `load_base_map(epd_demo_basemap)`
   - 循环 6 次 `epd_demo_show_clock_frame()`：依次对 5 个窗口调用
     `epd_gdey0426t82_write_partial_window()`，再用 `refresh_partial()` 统一刷新
   - `enter_deep_sleep()`，等待 2 s
   - `prepare_full_refresh()` + `clear_white()` + `enter_deep_sleep()`，等待 2 s
5. 输出 `Demo finished`，`app_main()` 释放面板句柄后返回

原 demo 在 `loop()` 末尾是 `while(1);`，所以实际上只运行一遍。

可选的扩展 demo 通过 Kconfig 开关启用（默认关闭）：

- `CONFIG_GDEY0426T82_DEMO_PARTIAL_FULLSCREEN`：用局部刷新路径显示
  `epd_demo_partial_full_image_1/2/3`
- `CONFIG_GDEY0426T82_DEMO_ROTATED_180`：使用旋转 180 度的初始化（数据方向翻转）
  显示 `epd_demo_full_image`

启动后串口日志会依次打印：

```text
I (...) app_main: GDEY0426T82 480x800 e-paper demo on ESP32-C3 (ESP-IDF v5.4.0)
I (...) epd_bus: SPI ready: SCLK=GPIO6 MOSI=GPIO7 CS=GPIO10 DC=GPIO4 RST=GPIO3 BUSY=GPIO5, 10000000 Hz
I (...) epd_gdey0426t82: GDEY0426T82 ready (480x800, BUSY timeout 30000 ms)
I (...) epd_demo: Clear screen: full refresh
I (...) epd_demo: Full refresh: epd_demo_full_image
I (...) epd_demo: Fast refresh: epd_demo_fast_image
I (...) epd_demo: Partial refresh: base map + 6 clock frames
I (...) epd_demo: Final clear screen: full refresh
I (...) app_main: Demo finished
```

## 工程结构

```text
ESP_INK/
├── CMakeLists.txt                         # 顶层 ESP-IDF 工程定义，project(esp32c3_gdey0426t82_demo)
├── sdkconfig.defaults                     # 默认配置（target、引脚、时钟等）
├── sdkconfig                              # 由 sdkconfig.defaults 生成的当前配置
├── partitions.csv                         # 4 MB flash 分区表（3 MB factory app）
├── README.md
├── scripts/
│   └── build.sh                           # 自动加载环境并执行 idf.py 的脚本
├── components/
│   └── epd_gdey0426t82/
│       ├── CMakeLists.txt
│       ├── include/
│       │   └── epd_gdey0426t82.h          # 公共面板 API（句柄、配置、窗口、刷新）
│       └── src/
│           ├── epd_gdey0426t82.c          # 面板驱动：命令、初始化、全刷/快刷/局部刷新
│           ├── epd_bus.h                  # 私有传输层接口
│           └── epd_bus.c                  # ESP-IDF SPI/GPIO 实现
└── main/
    ├── CMakeLists.txt
    ├── Kconfig.projbuild                  # menuconfig 中的 EPD 引脚、SPI、可选项
    ├── main.c                             # app_main：板级配置、初始化和 demo 调用
    ├── epd_demo.h
    ├── epd_demo.c                         # demo 业务编排和时钟窗口刷新
    └── assets/
        ├── epd_demo_images.h
        └── epd_demo_images.c              # 9 个位图资源（字节数据与原 demo 一致）
```

## 命名规范

- 文件、目录和构建脚本：`lower_snake_case`，ESP-IDF 配置文件名保持其约定名称。
- 公共函数：`模块前缀_动作`，例如 `epd_gdey0426t82_prepare_full_refresh()`、
  `epd_gdey0426t82_clear_white()`、`epd_demo_run()`。
- 私有函数/变量：`static`，文件作用域变量加 `s_` 前缀（如 `s_tag`、
  `s_clock_regions`）；常量宏全大写下划线（`EPD_DEMO_...`）。
- 类型：`lower_snake_case_t`（`epd_gdey0426t82_handle_t`、
  `epd_gdey0426t82_region_t`）；公共 API 宏以 `EPD_GDEY0426T82_` 开头。
- 驱动命令和刷新模式使用文件内 `enum` 命名，不再散落魔法数字。

## 与原始 Arduino demo 的对应关系

| 原始函数 / 数据 | 新名称 |
| --- | --- |
| `EPD_HW_Init()` | `epd_gdey0426t82_prepare_full_refresh()` |
| `EPD_HW_Init_Fast()` | `epd_gdey0426t82_prepare_fast_refresh()` |
| `EPD_HW_Init_180()` | `epd_gdey0426t82_prepare_full_refresh_rotated()` |
| `EPD_WhiteScreen_ALL()` | `epd_gdey0426t82_display_full()` |
| `EPD_WhiteScreen_ALL_Fast()` | `epd_gdey0426t82_display_fast()` |
| `EPD_WhiteScreen_White()` / `_Black()` | `epd_gdey0426t82_clear_white()` / `_clear_black()` |
| `EPD_SetRAMValue_BaseMap()` | `epd_gdey0426t82_load_base_map()` |
| `EPD_Dis_Part_RAM()` | `epd_gdey0426t82_write_partial_window()` |
| `EPD_Part_Update()` | `epd_gdey0426t82_refresh_partial()` |
| `EPD_Dis_Part()` / `EPD_Dis_PartAll()` | `epd_gdey0426t82_display_partial()` / `_display_partial_fullscreen()` |
| `EPD_Dis_Part_Time()` | `epd_demo_show_clock_frame()`（demo 层组合调用） |
| `EPD_DeepSleep()` | `epd_gdey0426t82_enter_deep_sleep()` |
| `Num` / `gImage_numdot` / `gImage_white` | `epd_demo_clock_digits` / `epd_demo_clock_dot` / `epd_demo_clock_blank` |
| `gImage_basemap` / `gImage_1` / `gImage_2` | `epd_demo_basemap` / `epd_demo_full_image` / `epd_demo_fast_image` |
| `gImage_p1` / `p2` / `p3` | `epd_demo_partial_full_image_1` / `_2` / `_3` |

## 实现细节

- **SPI**：使用 `SPI2_HOST`（ESP32-C3 的 FSPI），10 MHz、SPI mode 0、MSB first、
  `max_transfer_sz = 4096`、关闭 DMA；`MISO` 不接。每个字节通过
  `spi_device_polling_transmit()` 发送 8 bit 的 `SPI_TRANS_USE_TXDATA` 事务，
  与原 demo 的 `SPI.transfer(value)` 等价。CS 由 GPIO 按字节手动翻转。
- **GPIO**：`RST`、`DC`、`CS` 为输出且空闲为高；`BUSY` 为上拉输入，高 = 忙。
  初始化前会检查 6 个 GPIO 互不重复且都在 ESP32-C3 范围内。
- **延时**：Arduino `delay(ms)` -> `vTaskDelay(pdMS_TO_TICKS(ms))`，
  `CONFIG_FREERTOS_HZ=1000` 保证 1 ms 精度；深度睡眠后等待 100 ms。
- **BUSY 等待**：每 tick 轮询一次 `gpio_get_level()` 并 `vTaskDelay(1)` 让出 CPU，
  避免 Task Watchdog 复位；默认 30 s 超时（`CONFIG_GDEY0426T82_BUSY_TIMEOUT_MS`），
  超时返回 `ESP_ERR_TIMEOUT` 并由上层中止 demo。
- **窗口校验**：`epd_gdey0426t82_write_partial_window()` 要求宽度是 8 的倍数、
  X 起始地址按 8 对齐（与原 demo 一致）、窗口不越出 RAM 边界；数据长度为
  `width * height / 8` 字节。
- **显示数据**：9 个位图数组的 295,488 字节像素数据与原 `Ap_29demo.h` 逐字节一致，
  仅修改符号名称和文件归属。

## 配置项（`idf.py menuconfig` -> GDEY0426T82 E-Paper Demo）

| 配置项（完整名称加 `CONFIG_` 前缀） | 默认值 | 说明 |
| --- | --- | --- |
| `GDEY0426T82_SCLK_GPIO` | 6 | SPI SCLK |
| `GDEY0426T82_MOSI_GPIO` | 7 | SPI MOSI |
| `GDEY0426T82_CS_GPIO` | 10 | 片选 |
| `GDEY0426T82_DC_GPIO` | 4 | 数据/命令选择 |
| `GDEY0426T82_RST_GPIO` | 3 | 复位 |
| `GDEY0426T82_BUSY_GPIO` | 5 | BUSY 输入 |
| `GDEY0426T82_SPI_CLOCK_HZ` | 10000000 | SPI 时钟（默认 10 MHz） |
| `GDEY0426T82_BUSY_TIMEOUT_MS` | 30000 | BUSY 超时时间 |
| `GDEY0426T82_DEMO_PARTIAL_FULLSCREEN` | n | 可选：全屏局部刷新 demo |
| `GDEY0426T82_DEMO_ROTATED_180` | n | 可选：180 度旋转全刷 demo |

修改配置后重新执行 `./scripts/build.sh` 即可（`sdkconfig` 已存在时
`sdkconfig.defaults` 不会覆盖已保存的配置）。
