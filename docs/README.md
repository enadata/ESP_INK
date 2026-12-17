# ESP_INK 电子书阅读器文档

> 文档状态：设计基线 v1.2（2026-12-17；EPUB/图片/动态字体扩展）。
> 目标硬件：**ESP32-S3-WROOM-1-N8R2**（双核 240 MHz、8 MB Flash、2 MB PSRAM）+ GDEY0426T82 480×800 电子纸。
> 说明：当前仓库里可编译的代码仍是 ESP32-C3 demo；本目录描述的是改用 ESP32-S3 后的目标工程。实现时按本目录的契约推进，不在文档阶段修改 `sdkconfig` 或现有 demo。

## 1. 文档地图

| 文档 | 内容 | 主要读者 |
| --- | --- | --- |
| [需求文档](requirements.md) | 改工程要提供的功能、非功能约束、验收场景和范围边界 | 产品、测试、开发 |
| [设计文档](design.md) | S3 平台上的模块划分、任务模型、显示/EPUB/图片/排版/存储实现架构 | 固件架构、开发 |
| [API 文档入口](api/README.md) | API 通用约定、错误码、所有权规则和分册索引 | 固件开发、测试 |

API 文档按功能域分册：

| 分册 | 覆盖的功能 |
| --- | --- |
| [platform.md](api/platform.md) | BSP、SPI2 总线管理器、输入、存储、电源 |
| [graphics.md](api/graphics.md) | 逻辑画布、原生帧、1-bit 绘制、脏矩形 |
| [display.md](api/display.md) | 显示服务、PRESENT、刷新模式、基线、面板休眠 |
| [document.md](api/document.md) | 文档源、定位符、格式适配器、TXT/EPUB、元数据、二进制资源 blob |
| [image.md](api/image.md) | 书内图片流式解码、等比适配与 1-bit 抖动 |
| [font.md](api/font.md) | 动态字体目录、字体面、按需栅格化与回退 |
| [layout.md](api/layout.md) | 版式配置、排版键、分页索引、含文字/图片的 `page_job` |
| [reader.md](api/reader.md) | 阅读服务、打开/翻页/重排请求、字体目录扫描与实时字体预览事件 |
| [library.md](api/library.md) | 书库扫描（EPUB/TXT/元数据）、阅读设置、进度持久化 |
| [app-ui.md](api/app-ui.md) | 应用入口、屏幕契约、动作与事件循环边界 |

建议阅读顺序：需求 → 设计 → API 分册。API 文档中的类型名和函数名是 v1.2 的接口契约；实现时可以增加私有字段/辅助函数，但不能静默改变本文定义的所有权、调用上下文和错误语义。**这些 API 尚未在代码中实现**，目前仓库只有现有电子纸驱动和 demo。

## 2. 需求 → 设计 → API 对照

| 需求组 | 设计文档章节 | API 分册 |
| --- | --- | --- |
| FR-BOOT、FR-UI | §4.1、§4.10、§6 | [app-ui.md](api/app-ui.md)、[graphics.md](api/graphics.md) |
| FR-INPUT | §4.1、§4.2 | [platform.md](api/platform.md)（`input_*`）、[app-ui.md](api/app-ui.md) |
| FR-LIB | §4.9 | [library.md](api/library.md)、[platform.md](api/platform.md) |
| FR-DOC | §4.4、§4.11（图片块） | [document.md](api/document.md)、[image.md](api/image.md) |
| FR-IMG | §4.6、§4.11 | [image.md](api/image.md)、[layout.md](api/layout.md)、[graphics.md](api/graphics.md) |
| FR-FONT | §4.5 | [font.md](api/font.md)、[reader.md](api/reader.md) |
| FR-LAYOUT | §4.6 | [layout.md](api/layout.md) |
| FR-READ | §4.7、§4.4 | [reader.md](api/reader.md)、[layout.md](api/layout.md)、[document.md](api/document.md) |
| FR-SET、FR-PROG | §4.5、§4.6、§4.9 | [reader.md](api/reader.md)、[library.md](api/library.md)、[font.md](api/font.md)、[app-ui.md](api/app-ui.md) |
| FR-DISP | §4.3 | [display.md](api/display.md)、[graphics.md](api/graphics.md) |
| FR-PWR | §4.3.5、§4.8 | [display.md](api/display.md)、[platform.md](api/platform.md) |
| NFR-MEM | §3.3、§5 | [api/README.md](api/README.md) 及模块内存规则 |
| NFR-PERF | §3.1、§5、§6 | 各模块 API 的调用上下文与队列规则 |
| NFR-REL | §4.3.5、§4.9、§6、§7 | [display.md](api/display.md)、[library.md](api/library.md) |
| NFR-TEST | §7 | [api/README.md](api/README.md) 的 fake/host 测试约定 |

需求 ID 的唯一定义在 [requirements.md](requirements.md)；设计章节编号以 [design.md](design.md) 为准。新增接口或模块时先补需求 ID 和设计章节，再补 API 分册，避免出现“有函数没有需求、或有功能没有接口”的孤岛。

## 3. 项目基线与待确认事项

本套文档统一采用以下基线；未确认项在实现前需要由硬件/产品拍板，但不改变分层：

- 目标模组 **ESP32-S3-WROOM-1-N8R2**：8 MB Flash、2 MB PSRAM；ESP-IDF 5.4 可作为起始版本。
- 显示：GDEY0426T82 480×800、1-bit、48,000 B 一帧；继续使用现有 `epd_gdey0426t82` 驱动作为低层面板接口。
- 输入：至少提供**上一项/上一页、下一项/下一页、确认、返回**四类语义按键；`MENU` 为可选键。物理布局和有效电平由 BSP 配置决定；V1.0 输入层只报去抖后的边沿，不做长按/自动连发。
- 存储：EPUB/TXT 书、转换后的 EPUB 和 `.ttf`/`.otf` 字体文件在 microSD（FAT）；内部 LittleFS 存进度/索引与可重建缓存，NVS 存设置。SD 与面板共用 SPI2，由 BSP 总线管理器仲裁。
- 电源：以“面板休眠 + 按键唤醒的 MCU 深度休眠”为目标；具体 LDO、电池检测和唤醒 GPIO 由硬件原理图确认。没有电池硬件的开发板可以使用面板休眠/常电降级路径。
- 首版为离线阅读器：**设备端原生支持 EPUB 2.0/3.x 可重排书（非 DRM）与 TXT（UTF-8/GB18030）**，并显示书内 JPEG/PNG/GIF（首帧）/BMP 块级图片；PDF/MOBI/AZW3/FB2/HTML/Markdown 由 PC 端工具转为 EPUB 后阅读。正文字体从 SD 动态加载 `.ttf`/`.otf`（最多 16 个有效字体），设置中可实时切换/预览；目录/书签/搜索、封面缩略图（P1）、行内图/P1 样式、OTA 更新界面和联网导入属于后续范围。

需要优先确认的硬件/产品事项列在 [requirements.md](requirements.md) §9，包括：S3 模组最终型号、面板/按键引脚、SD 接线、唤醒电路、随附/推荐字体与授权、动态字体引擎选型与许可、刷新阈值、EPUB 覆盖范围/CSS 子集、转换工具选型与许可证、图片抖动观感。它们未确认之前，本文档中的参数均属于“设计默认值”，不是已验证的硬件结论。

## 4. 文档维护约定

- 需求变化：先改 `requirements.md` 的 FR/NFR 条目与验收场景，再改 `design.md` 和对应 API 分册。
- 接口变化：同时更新 API 签名、错误语义、调用上下文、所有权说明和需求追踪表。
- 每个 API 分册顶部标明“状态：目标接口，未实现”；实现落地后改为对应源码路径并附提交/版本标识。
- 旧版单文件架构文档 `reader-architecture.md` 已拆分为上述分册并退休；后续不要在两处维护同一份设计。
