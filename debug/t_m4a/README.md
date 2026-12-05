# HTTP M4A 流式播放验证

独立 ESP-IDF 5.5.3 / ESP32-S3 工程，使用当前 `boards/esp32s3/nomadcast.h` 引脚。
不挂载 SD，不下载临时文件，不调用主固件的转封装或音频服务。

链路：`WiFi → esp_http_client → esp_extractor 1.0.7 → AAC decoder → PCM16 → I2S`。
解码器复用仓库 `esp_audio_codec 2.4.1`，只引入该组件，不引入 ADF pipeline。
耳机走 ES8156，喇叭走板载 I2S DAC/功放；根据插孔电平切换功放。

## esp_extractor / esp_player 能否解决

- **esp_extractor** 负责解封装，支持自定义 read/seek/size 回调，所以输入可以是 SD、HTTP 或内存。
  它不负责 WiFi、HTTP 请求、音频解码或 I2S。本工程实现 HTTP 回调验证它能否用于当前 M4A。
- **esp_player** 提供完整的解封装、解码、渲染和播放控制，支持 HTTP(S)、M4A。
  采用它还需适配当前板的音频输出及服务生命周期；本工程没有接入它。
- `moov` 在前的普通 M4A 是顺序输入的优先测试对象；`moov` 在后通常需要向文件尾跳读索引，
  再回到音频区。HTTP Range 可以提供这种随机访问，无需把完整文件存入 RAM/SD。
  顺序输入、尾部索引、服务器不支持 Range 的组合不能承诺即时播放。
- 这里的“流式”是**有界缓存、边取边播**，可以包含多个 Range 请求，不表示一定只有一个连续 GET。
  索引、容器变体、编码兼容性仍需按实际播客文件实测。

官方参考：
[Extractor API / README](https://github.com/espressif/esp-adf-libs/tree/master/esp_extractor)、
[MP4 indexing controls](https://github.com/espressif/esp-adf-libs/blob/master/esp_extractor/include/impl/esp_mp4_extractor.h)、
[ESP Player](https://components.espressif.com/components/espressif/esp_player)。

## 准备对照文件与服务器

PC 上安装 FFmpeg 后，在自己的媒体目录执行（不要覆盖原始文件）：

```powershell
# 同一 AAC 内容，moov 在尾部
ffmpeg -i input.m4a -map 0:a:0 -c:a aac -profile:a aac_low -b:a 96k tail.m4a
# 只移动 moov，音频保持一致
ffmpeg -i tail.m4a -map 0:a:0 -c:a copy -movflags +faststart front.m4a
```

建议用至少几分钟的文件，避免小文件被 4 KiB 解析缓存提前读完而无法判断是否边播边取。
AAC-LC 单声道、双声道先跑通，再测试真实播客 HE-AAC、重定向和 HTTPS。
本机未预装 FFmpeg，工程不自动生成或下载媒体。

从本目录运行（将目录改为媒体所在位置）：

```powershell
python tools/serve_m4a.py --directory D:/Media/m4a --port 8000
# 另一个终端：故意忽略 Range 的对照服务
python tools/serve_m4a.py --directory D:/Media/m4a --port 8001 --no-range
# 可选弱网测试，单位 KiB/s
python tools/serve_m4a.py --directory D:/Media/m4a --port 8002 --kbps 24
```

板和 PC 连接同一 LAN，URL 填 PC 的 LAN IP；允许相应端口的入站连接。
这里提供的服务器明确实现 206/Content-Range，避免依赖不同版本 `python -m http.server` 的 Range 行为。

## 配置与构建

在已激活 ESP-IDF 的 PowerShell 中：

```powershell
cd D:/Codes/NomadCast/debug/t_m4a
idf.py menuconfig
# HTTP M4A test: SSID / password / URL / Range / volume / time limit
idf.py build
idf.py -p COMx flash monitor
```

SSID/密码只写入被 git 忽略的 `sdkconfig`，不要把真实凭据放进 defaults。
默认 Range 开启，播放时限 60 秒、PCM 音量 25%。时限从 HTTP 打开前计时，
只在帧之间检查；同步网络调用可能再等待其 10 秒超时，不是实时取消保证。
`M4A_MAX_SECONDS=0` 播到 EOS。每次启动只执行一次；修改 URL/模式后重新构建烧录。
本工程使用独立 NVS/WiFi 初始化，不与主固件 WiFi 服务同时运行。

## 测试矩阵与判据

| 文件 | 服务 | 固件 Range | 观察重点 |
|---|---|---|---|
| front.m4a | 8000 | 开 | 基线：AAC 解码和声音是否正常 |
| tail.m4a | 8000 | 开 | 尾部索引跳读，首声前是否只读取部分文件 |
| front.m4a | 8001 | 关 | 纯顺序 HTTP；记录实际结果 |
| tail.m4a | 8001 | 关 | 顺序输入的边界，可能扫描完整文件或解析失败 |
| tail.m4a | 8001 | 开 | 非零 seek 收到 200 时明确报错，禁止错位解码 |
| front/tail | 8002 | 开 | 声音连续性、首声耗时、网络停顿表现 |

串口输出：

- `GET offset=... status=...`：每次实际 HTTP 请求；非零跳转必须得到匹配的 206。
- `Parsed in ... received=.../total`：索引解析耗时和实际接收字节数。
- `FIRST_PCM: ... HTTP bytes=.../total`：首批 PCM 已提交 I2S 的耗时及接收量。
  它不是麦克风测得的实际首声时间。
- 周期日志：PCM 帧数、HTTP 字节累计、seek 数、空闲堆和主任务栈最低余量。
- `RESULT=PASS reason=time_limit`：时限内已经输出 PCM，无已报告错误；只证明片段播放。
  `reason=EOS` 才表示完整读至结束。`FAIL` 表示解析、网络、解码或输出失败。

**边取边播的证据**：足够大的文件，FIRST_PCM 时实际接收字节明显少于总长度，
有可听且连续的声音，服务器日志显示按需请求；仅有 PASS 不能证明没有先读完整文件。
累计字节含重复 Range 读取，可以大于文件长度。客户端 socket 还可能提前缓存少量未消费数据。
无 Content-Length 的 chunked 输入 total=0，不能使用上述字节比判据。

本工程先覆盖 AAC in M4A，不支持 ALAC、DRM，也未验证全部 fragmented MP4 变体。
AAC 解码开启 AAC+；HE-AAC 的采样率/声道行为应以真实文件的 PCM 日志和听测为准。
PCM 输出固定为 16 bit 单/双声道；mono 显式复制到 stereo I2S slots，MCLK=256×采样率。
解封装输出池 64 KiB，PCM 缓冲 16 KiB（最多扩至 64 KiB），未启用动态索引；
大文件索引仍可能占用较多堆，不能将整个工程的内存用量视为固定 64 KiB。
没有生产级预缓冲、重连续播、跨请求 ETag 校验或播放进度 seek；测试期间服务器文件应保持不变。
HTTPS 使用系统证书包校验，局域网自签证书需要另行配置可信 CA。

## 验证范围

主机检查 fixture 服务的 200、206、HEAD、416、无 Range 对照及目录越界：

```powershell
python tools/test_serve_m4a.py
# 安装有 MinGW/host GCC 时，编译实际 http_source.c 注入错误响应
python tools/test_http_source.py
```

ESP-IDF 5.5.3 / ESP32-S3 的 Range 模式完整构建已通过。
fixture 服务的 4 组检查，以及实际 HTTP 适配器的短读、seek、EOF、忽略/错误 Range、
长度变化、截断、404、重定向故障注入检查均通过。
编译只能验证 API 和链接兼容；尚未烧录或验证实际声音，需要上板运行以上矩阵。
