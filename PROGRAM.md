# 项目概览

基于 ESP-IDF v5.5.3，目标平台 ESP32-S3，实现一个带触摸屏的播客播放器（Podcast Player）。

硬件参考：Leisound V1 板，集成 ES8156 DAC、GT911 触摸、SDMMC、LCD、Wi-Fi、电池管理等外设。

---

# 项目结构

```
NomadCast/
├── main/                   # ESP-IDF 入口 (app_main)
├── drivers/                # 芯片级驱动层
├── components/             # 硬件抽象组件层
├── sys/                    # 系统服务层
├── apps/                   # 应用层
├── board/                  # 板级配置
├── vendor/                 # 第三方库
├── debug/                  # 各模块独立测试程序
├── docs/                   # 文档与数据手册
├── refer/                  # 外部参考代码
├── tools/                  # 开发工具
└── scripts/                # 构建/烧录等脚本
```

---

# 分层架构

## 分层总览

```
┌──────────────────────────────────────┐
│  apps/         应用层                 │  UI 页面、业务逻辑、交互流程
├──────────────────────────────────────┤
│  sys/          系统服务层             │  事件总线、状态管理、UI 框架
├──────────────────────────────────────┤
│  components/   硬件抽象组件层          │  功能模块封装（独立可复用）
├──────────────────────────────────────┤
│  drivers/      芯片级驱动层           │  裸驱动：I2C/SPI/SDMMC 协议、寄存器操作
├──────────────────────────────────────┤
│  board/        板级配置               │  引脚定义、外设使能、硬件参数
└──────────────────────────────────────┘
```

**依赖方向**：`apps → sys → components → drivers → board`
上层可以调用下层，下层不感知上层。同层组件之间通过 sys 的事件总线解耦。

---

## drivers/ — 芯片级驱动层

**职责**：封装芯片的寄存器和通信协议，提供最底层的读写接口。不包含业务逻辑，不依赖 FreeRTOS 特性（除必要的延时和锁）。

**设计原则**：
- 每个驱动是独立的 ESP-IDF component（有自己的 `CMakeLists.txt`）
- 头文件暴露初始化、读写等最小 API
- 所有时序和寄存器操作内聚在 `.c` 中，调用者无需关心协议细节
- 驱动只对上层 component 暴露，app 层不应直接调用驱动

| 目录 | 芯片 | 协议 | 功能 | 状态 |
|------|------|------|------|------|
| `drivers/es8156/` | ES8156 | I2C + I2S | 音频 DAC 驱动，音量/静音/采样率控制 | 已实现 |
| `drivers/gt911/` | GT911 | I2C | 电容触摸控制器，读取坐标与手势 | 已实现 |
| `drivers/sdmcc/` | ESP32-S3 SDMMC | SDMMC 1-bit | SD 卡读写驱动 | 已有原型（见 debug/t_sd） |

**命名规范**：
- 文件名：`es8156.c / es8156.h`
- API 前缀：`es8156_init()`, `es8156_set_volume()`, `gt911_read_touch()`

---

## components/ — 硬件抽象组件层

**职责**：将 drivers 封装为有意义的硬件功能模块。每个 component 代表一个"功能单元"，提供更高层次的 API，内部管理状态和事件。

**设计原则**：
- 每个组件是独立的 ESP-IDF component
- 依赖对应的 driver（例如 `components/audio` 依赖 `drivers/es8156`）
- 通过事件回调或消息队列与上层通信（不直接调用上层代码）
- 可单独在 debug 目录下编写测试

| 目录 | 功能 | 依赖驱动 | 状态 |
|------|------|----------|------|
| `components/board_leisound/` | Leisound V1 板级硬件抽象：电源、I2C、ES8156、I2S、SD 卡初始化 | es8156 | 已实现 |
| `components/audio/` | 音频播放管理：解码、音量、播放控制 | es8156 | 待实现 |
| `components/battery/` | 电池电量检测、充放电状态 | ADC（内置） | 待实现 |
| `components/button/` | 物理按键扫描、消抖、长短按识别 | GPIO（内置） | 待实现 |
| `components/display/` | LCD 显示驱动与帧缓冲管理 | SPI/LCD 控制器（内置） | 待实现 |
| `components/flash/` | 内部 Flash 参数存储（NVS 封装） | NVS（内置） | 待实现 |
| `components/rtc/` | RTC 时钟管理、定时唤醒 | RTC（内置） | 待实现 |
| `components/storage/` | SD 卡文件系统挂载、文件读写 | sdmmc | 待实现 |
| `components/wifi/` | Wi-Fi 连接管理、网络状态 | Wi-Fi（内置） | 待实现 |

**命名规范**：
- 文件名：`audio_player.c / audio_player.h`
- API 前缀：`audio_play()`, `audio_pause()`, `battery_get_level()`

---

## sys/ — 系统服务层

**职责**：提供系统级的服务，连接 components 和 apps。负责跨模块的状态管理、事件分发、UI 框架和全局资源的生命周期。

**设计原则**：
- 系统层不直接访问 drivers，只通过 components 操作硬件
- 事件总线是 sys 的核心：components 发布事件，apps 订阅事件
- UI 框架统一管理所有界面的创建、切换和销毁

| 目录 | 功能 | 依赖 | 状态 |
|------|------|------|------|
| `sys/events/` | 事件总线：事件定义、发布/订阅、消息队列 | - | 待实现 |
| `sys/managers/` | 系统管理器：电源管理、任务调度、状态机 | components | 待实现 |
| `sys/ui_lvgl/` | LVGL 框架初始化、主题/样式、页面栈管理 | components/display | 待实现 |

**关键设计**：
- **事件总线**：使用 FreeRTOS 消息队列 + 事件循环，解耦 components 和 apps。例如 battery component 发布 `BATTERY_LOW` 事件，settings app 和 podcast app 各自订阅处理。
- **页面管理**：基于 LVGL 的页面栈，支持页面切换动画和返回栈。每个 app 注册自己的页面工厂函数。
- **状态机**：系统级状态（启动、待机、播放、设置、关机）由 managers 维护，apps 通过事件获取状态变更。

---

## apps/ — 应用层

**职责**：用户可见的功能页面，实现具体的 UI 和交互流程。每个 app 是一个独立的功能模块，拥有自己的 LVGL 页面和事件订阅。

**设计原则**：
- 每个 app 是一个独立的 ESP-IDF component
- 通过 sys/ui_lvgl 注册页面，通过 sys/events 获取系统事件
- app 之间不直接相互调用，通过事件总线通信
- 每个 app 有自己的初始化函数，由 main 统一调用注册

| 目录 | 功能 | 核心页面 | 状态 |
|------|------|----------|------|
| `apps/podcast/` | 播客播放器：列表浏览、播放控制、进度条、封面 | 播放页、列表页、详情页 | 待实现 |
| `apps/settings/` | 系统设置：Wi-Fi、音量、亮度、关于、时间 | 设置主页、Wi-Fi 页、关于页 | 待实现 |

**命名规范**：
- 文件名：`podcast_player.c / podcast_player.h`, `podcast_list.c / podcast_list.h`
- API 前缀：`podcast_app_init()`, `settings_app_init()`

---

# 入口与初始化

## main/ — ESP-IDF 入口

`main/NomadCast.c` 的 `app_main()` 是固件入口。初始化顺序：

```
1. board_init()       — 板级外设初始化（引脚、电源）
2. drivers 初始化       — ES8156, GT911, SDMMC
3. components 初始化    — audio, display, storage, wifi, battery, button, rtc
4. sys/events 初始化    — 事件总线启动
5. sys/managers 初始化  — 系统状态机启动
6. sys/ui_lvgl 初始化   — LVGL + 页面栈初始化
7. apps 初始化          — 各 app 注册页面，进入默认首页
```

---

# 板级配置

## board/

存放具体板子的引脚定义和外设配置，与代码逻辑分离，方便适配不同硬件版本。

| 文件 | 内容 |
|------|------|
| `components/board_leisound/board_leisound.h` | Leisound V1 板的引脚宏定义 + 初始化 API |
| `components/board_leisound/board_leisound.c` | 电源、I2C、ES8156、SD 卡初始化实现 |

---

# 测试与调试

## debug/

每个子目录是一个独立的 ESP-IDF 项目（有自己的 CMakeLists.txt），用于单独测试某个硬件模块。

| 目录 | 测试目标 | 状态 |
|------|----------|------|
| `debug/t_hello/` | 最简 Hello World，验证编译和烧录链路 | 通过 |
| `debug/t_sd/` | SD 卡读写测试（SDMMC 1-bit） | 通过 |
| `debug/t_display/` | LCD 显示测试 | 待验证 |
| `debug/t_display_touch/` | LCD + 触摸联合测试 | 待验证 |
| `debug/t_earphone/` | ES8156 耳放输出测试 | 待验证 |
| `debug/t_earphone2/` | ES8156 耳放输出测试（第二版原理图） | 通过 |
| `debug/t_speaker/` | 扬声器蜂鸣测试（I2S 正弦波输出） | 通过 |
| `debug/t_key/` | 物理按键扫描测试 | 待验证 |
| `debug/t_touch/` | GT911 触摸芯片测试 | 通过 |
| `debug/t_play/` | M4A 音频播放测试（SD 卡 + ESP-ADF 管线，支持 SD/HTTP 双源） | 编译通过 |

---

# 辅助目录

| 目录 | 用途 |
|------|------|
| `docs/` | 数据手册（GT911-GOODIX.pdf）、硬件原理图 |
| `refer/` | 外部参考代码，用于借鉴和对比 |
| `vendor/esp-adf/` | ESP-ADF 音频开发框架（需初始化 submodule: esp-adf-libs, esp-sr） |
| `vendor/esp-adf/components/audio_board/include/` | 自定义板级 stub（board.h, board_def.h, board_pins_config.c） |
| `tools/` | 开发辅助工具 |
| `scripts/` | 构建、烧录、打包等快捷脚本 |

---

# 开发约定

1. **命名**：文件名和函数名统一用小写+下划线。组件 API 前缀与组件名一致。
2. **错误处理**：所有初始化函数返回 `esp_err_t`，调用方必须检查返回值。
3. **日志**：使用 ESP-IDF 的 `ESP_LOGI`/`ESP_LOGW`/`ESP_LOGE` 宏，tag 用组件名。
4. **内存**：优先静态分配或从栈分配，少用堆。堆分配用 `malloc`/`free` 并在同模块内配对释放。
5. **新组件**：添加新目录时，需要创建 `CMakeLists.txt` 并通过 `idf_component_register` 注册，确保在根 `CMakeLists.txt` 的 `EXTRA_COMPONENT_DIRS` 中声明路径。
6. **驱动先行**：先写 driver → 再写 component → 再写 sys → 最后写 app。每个 driver/component 在 debug 下写独立测试。

# 架构与规范
- 高内聚、低耦合。 模块拥有独立职责，禁止无必要的跨模块内部状态访问。
- 模块上下文封装。 模块运行状态统一封装于 xxx_ctx_t，减少散装全局变量。
- 最小可见性。 非公开变量和函数使用 static，公共头文件只暴露必要接口。
- 单一事实来源。 同一业务状态只允许存在一个权威数据源。
- 单一写入者。 共享资源和状态尽量由唯一任务或模块负责修改。
- 事件驱动优先。 使用 Event、Notification、Queue、中断等机制减少无意义轮询。
- 显式状态机。 复杂业务流程使用 FSM，避免大量关联 Flag 和隐式状态。
- 单向依赖。 禁止模块循环依赖，业务层与平台实现保持合理隔离。
- 机制与策略分离。 驱动提供能力，业务层决定何时及如何组合使用这些能力。
- 任务最小化。 不为每个模块无条件创建独立任务，合理复用执行上下文。
- 中断最小化。 ISR 只执行必要操作，复杂业务转移至任务上下文。
- 明确资源所有权。 内存、Buffer、文件句柄、外设句柄必须有明确的拥有者及释放责任。
- 资源生命周期对称。 初始化、启动、停止、销毁必须具有明确的生命周期管理。
- 内存分配可预测。 优先静态分配或初始化阶段分配，减少运行时内存碎片及不可预测分配。
- 资源使用有界。 Buffer、Queue、Cache、重试次数等必须具有明确上限及溢出处理机制。
- 避免无意义阻塞。 禁止忙等待；可能阻塞的操作必须具备合理的超时或取消机制。
- 最小临界区。 避免持锁执行耗时 I/O、延时或其他不可预测操作。
- 快慢路径分离。 实时任务不得被非实时存储、日志、网络或 UI 操作无必要地阻塞。
- 配置与状态分离。 硬件配置、业务配置、运行状态、统计信息应明确区分。
- 错误必须可处理。 不得无故忽略错误码，关键操作必须考虑异常恢复与降级机制。
- 幂等与可恢复。 模块应尽可能支持安全的重复启动、停止及重新初始化。
- 增量处理与零拷贝优先。 避免不必要的数据复制、全量重建和重复计算。
- 平台相关代码隔离。 需要复用的核心业务、算法和协议不得直接依赖具体芯片。
- 可观测、可测试。 关键模块应提供必要日志、状态、统计信息及独立测试能力。
- 简单性优先。 遵循 KISS、YAGNI、DRY，不进行没有明确收益的抽象、封装或优化。

# 执行要求
- 上述原则默认适用，但不得机械执行。
- 当实时性、内存占用、功耗或硬件限制与上述原则冲突时，以明确的工程需求为准。
- 任何架构例外都应说明原因、适用范围和潜在风险。
- 不得为了满足形式上的代码规范而引入不必要的 Task、Queue、Mutex、内存复制或抽象层。
- 代码设计应优先从架构层面消除问题，而不是依赖补丁解决问题。

## 字体资源的分区与生命周期

- 当前使用 `partitions_ota.csv`。`factory`、`ota_0` 的偏移和 5 MiB 大小保持不变；原来闲置的 LittleFS 区域划出 `fonts` 数据分区（`0xA20000`，3 MiB），剩余 `storage` 位于 `0xD20000`，大小为 `0x2E0000`（2.875 MiB）。
- `system/uilv/fonts/font_harmony.c` 仍是唯一字库源。构建工具 `tools/build_font_resource.py` 将位图和大字形描述生成到 `build/font_resource/fonts.bin`，将较小的字符映射、字距及字体元数据编译进应用。构建不依赖额外的字体转换器或 Node.js；资源超过分区容量会直接报错。
- 资源格式 v1 使用小端序、16 字节 LVGL 大字形描述；C 端静态检查字段布局。启动时先校验完整头部（格式版本、长度、偏移、源文件身份等），再校验整个载荷 CRC32。头部必须与当前应用构建时的预期值完全一致，防止错误资源与固件元数据混用。
- `font_resource` 在 UI 初始化时同步执行一次校验，以 `esp_partition_mmap` 映射实际镜像长度；字形数据直接从 Flash 读取，不整库复制到 RAM。映射由该模块持有直到重启，不允许运行期间覆盖字体分区；不创建后台任务或轮询定时器。
- Montserrat 英文字体继续内置；工具从当前中文翻译中自动提取电量保护及确认/取消所需字符，生成小型应急中文字库。字体缺失、损坏或不匹配时保留这些提示，其余中文内容可能缺字。英文数字和 LVGL 符号仍可使用。
- `idf.py build` 自动生成字库；`idf.py flash` 自动烧录分区表、应用和字体，`idf.py fonts-flash` 可单独烧录当前构建的字体。首次迁移必须完整烧录，单独上传 `NomadCast.bin` 的 OTA 无法迁移分区表或安装字库。
- 当前在线 OTA 只更新应用，字体分区保持只读共用；字库及其元数据未变化时无需重新烧录字体。字库变化需要配套部署对应资源与固件。当前没有字体在线更新协议；若以后支持，必须处理断电恢复以及旧固件回退的兼容性，不能直接原地覆盖唯一一份正在使用的字库。

## 电量保护的事件与生命周期

- `battery_monitor` 每 10 秒采样一次 ADC，发布 `APP_EVENT_BATTERY_CHANGED` 更新图标；保护事件独立于图标档位，低于 15% 发布 `APP_EVENT_BATTERY_LOW`（恢复到 18% 后重新布防），确认低于 5% 发布 `APP_EVENT_BATTERY_CRITICAL`。
- 保护事件通过现有事件总线保留并复制电量/充电状态载荷，不占用按键 FIFO；临界事件一旦发布便锁存，后续电压回升不会撤销关机。订阅者负责底部弹窗和关机动作，主循环不轮询电量。
- 关机流程使用显式状态机：提示 → 停止应用并保存进度 → 等待文件收尾 → 深睡。LVGL 定时器在初始化时预留、平时暂停，仅在临界事件触发后启用；100 ms 检查用于推进现有异步收尾接口，提示至少保留 3 秒，收尾总期限为 12 秒。
- 启动早期同步调用 `battery_probe()` 检查开机资格：此时保护订阅者、UI 和应用生命周期尚未就绪，需在启动应用前阻止低于 5% 的设备正常开机。该同步检查仅用于启动安全门禁，不参与运行时保护轮询。

## 熄屏与触摸休眠

- 手动或自动熄屏时，关闭 LCD/背光、禁用并清空 LVGL 触摸输入，再让 CST836U 进入硬件深睡。屏幕点击、手势不作为唤醒源；用户通过电源键恢复屏幕，闹钟和电量保护仍可显式请求亮屏。
- CST836U 深睡后只能通过 RST 恢复。PCB V1.2 的触摸与 LCD 共用 RST，因此由 `sleep_monitor` 在背光关闭时协调触摸复位、LCD 重新初始化及整屏重绘，最后亮屏并恢复触摸。恢复后等待触摸释放，避免跨休眠的按压误触。
- 触摸休眠失败时仍保持软件输入禁用；触摸恢复失败时保留物理按键操作并记录错误。LCD 恢复失败时保持熄屏，允许后续电源键重试。播放、下载和 MCU 主循环继续运行。
