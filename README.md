# Cubee AI 桌宠 · CoreS3

用一台 **M5Stack CoreS3** 做能听、能说、会眨眼的桌面伙伴。接上 USB-C，完成首次烧录和配网，等它眯起眼睛，说一句 **“Hi Jason”**。看到它进入聆听表情再提问。

本工程只面向 CoreS3（ESP32-S3，16 MB Flash，产品型号 `CB-VRB-001`）。麦克风、扬声器和屏幕均使用机身内置硬件。唤醒在本地完成，语音对话需要联网、已分配的 Cubee 设备身份和可用的语音服务。源码仓库不包含设备密钥。

## 日常使用

| 你做什么 | 桌宠的反应 |
| --- | --- |
| 联网后等待 | 困倦表情，本地 WakeNet 监听唤醒词 |
| 说 “Hi Jason” | 播放醒来动画，连接就绪后切换为聆听表情 |
| 发起对话 | 聆听时视线聚焦，播放回答时出现口型。支持按会话能力选择半双工或带回声消除的全双工 |
| 在 Cubee 端调整音量 | `speakerVolume` 范围为 0–100，初始值 85，0 为静音。成功后保存，重启仍有效 |
| 说再见 | 收到服务端结束指令后退出对话，恢复待机。连续 20 分钟无对话活动也会退出 |
| 需要换 Wi-Fi | 重启后在连接 Wi-Fi 提示期间轻触屏幕，进入配网 |

正常对话时触屏不会开始、打断或结束会话。待机音频只用于本地唤醒检测。唤醒模型为乐鑫的 `wn9s_hijason`。

## 首次安装

准备 CoreS3、一根支持数据传输的 USB-C 线、2.4 GHz Wi-Fi 和一份与本机对应的设备身份。以下命令以 Linux 或已接入 USB 的 WSL 为例。串口名按设备调整。

### 1. 构建并烧录

使用 ESP-IDF **v6.1.0** 的开发终端，确认 `idf.py --version` 输出为 v6.1。首次构建需要联网下载锁定版本的组件。

```bash
git clone --recurse-submodules https://github.com/cubeeAi/cubee-ai-cores3.git
cd cubee-ai-cores3
idf.py build
idf.py -p /dev/ttyACM0 flash
```

已有工作区在拉取代码后运行 `git submodule update --init --recursive`，让共享 SDK 与当前固件锁定的提交一致。

工程已指定 `esp32s3`。完整烧录包含引导程序、分区表、OTA 初始数据、应用和唤醒模型。只刷应用可能导致本地唤醒不可用。首次安装会替换原固件和分区表，有旧系统数据的设备请先备份。

### 2. 写入本机身份

如果设备已经有本项目对应的 `factory_nvs`，跳过这一步。开发板首次安装时，将平台导出的私有 JSON 放在仓库外。需要 `deviceId`、`secret`、`productKey` 三个字符串字段，产品标识应为 `CUAIJHKHGYTH`。没有身份时可以构建和烧录，无法登录平台。

关闭串口监视器，在同一个 ESP-IDF 终端执行以下命令。

```bash
chmod 600 "$HOME/device.json"
python scripts/provision_cubee_device.py --port /dev/ttyACM0 --credentials "$HOME/device.json"
```

工具检查芯片、分区布局和空白状态，只向空白出厂分区写入，读回一致后重启。如果提示已有数据，请先核实设备来源和备份。旧版调试固件的普通 NVS 身份不会自动迁移。不要整片擦除已配发设备，也不要分享私有 JSON、分区镜像或完整 Flash 备份。分区只读标志不能替代 Flash 加密。

### 3. Wi-Fi 配网

1. 首次启动时，屏幕交替显示 `Cubee-XXXX` 热点名、八位随机密码和配网地址。
2. 手机连接该热点，若系统提示网络无法访问互联网，保持连接。在浏览器打开 [本地配网页](http://192.168.4.1)。
3. 选择家庭 Wi-Fi，输入密码。桌宠取得 IP 后才会保存并重启。配网窗口每次持续 10 分钟。
4. 等屏幕进入待机，说 “Hi Jason”。初次连接需要校时和认证，排障时可用 `idf.py -p /dev/ttyACM0 monitor` 查看日志。

## 实时诊断与固件升级

### 查看诊断日志

设备在线后，在平台写入 `diagnosticLogging`，例如下面的属性值。

```json
{"enabled": true, "categories": ["system", "network", "audio"]}
```

- `system` 每 30 秒记录运行时长和剩余堆内存，`network` 记录 MQTT 连接变化，`audio` 记录语音状态变化。固件只发送预设的状态信息，不采集语音内容、密钥和下载地址。原来的 `voiceTraceEnabled` 独立控制语音链路跟踪。
- 默认关闭。启用后配置跨重启保留，日志通过 `cubee/{deviceId}/log` 发送。离线记录使用 256 KiB 的循环分区，恢复连接后限速补发。日志为 QoS 0，可能丢失，不能当作可靠审计记录。
- 诊断结束后，保留相同的类别列表，把 `enabled` 改为 `false`。以设备遥测回报的实际值为准。

### 从旧版迁移到 A/B 升级

已有旧固件的板子需要先备份，再按首次安装步骤用 USB 完整烧录一次，让回滚引导程序、分区表、OTA 初始数据和唤醒模型配套生效。标准烧录清单不写 `factory_nvs`，不要整片擦除。仅替换 app 会沿用旧分区表，无法建立新的升级状态和日志分区。

| 用途 | 起始地址 | 容量 |
| --- | --- | --- |
| A · `ota_0` | `0x20000` | 4032 KiB |
| B · `ota_1` | `0x410000` | 4032 KiB |
| 唤醒模型 | `0x800000` | 256 KiB |
| `ota_state` | `0x840000` | 64 KiB |
| `diag_log` | `0x850000` | 256 KiB |

1. 发布新版本时递增 [PROJECT_VER](CMakeLists.txt)，构建并检查 `build/cubee_ai_cores3.bin` 未超过单槽容量。平台的 `MAIN / FIRMWARE` 使用这个单独的 app 镜像。模型、引导程序和分区表不随应用 OTA 更新。
2. 使用与 [CoreS3 公钥](main/ota_signing_public.pem) 配对的私钥在仓库外签署平台升级清单。只有公钥随应用分发。设备通过已有 MQTT 连接报告 `versionInfo`，平台用内置的 `ota.switch` 下发手动升级，进度见 `otaProgress`。
3. 保持设备供电并退出对话。升级会检查签名、兼容性和文件大小，经 HTTPS 下载至非活动槽并校验镜像摘要。升级期间暂停接受新的唤醒和普通控制。
4. 重启后先做本地启动检查，包含音频初始化和唤醒模型加载。待确认的新镜像自检失败时触发回滚，联网后查看任务终态、实际槽位和版本。下载完成或接单成功都不能替代最终版本确认。

## 排障

| 现象 | 优先检查 |
| --- | --- |
| 没有串口 | USB 数据线、系统串口权限和 WSL 的 USB 映射 |
| 提示检查设备身份分区 | 产品是否匹配，是否完成一次性身份写入 |
| 提示检查唤醒模型 | `build/flash_args` 中应有 `0x800000 srmodels/srmodels.bin`，确认已执行完整烧录 |
| 持续重连 | 路由器、DNS、网络校时和 MQTT TLS 连接 |
| 有口型但无声 | 在 Cubee 端检查音量是否为 0，再检查会话是否有音频下行 |

## 开发与验证

| 入口 | 职责 |
| --- | --- |
| [启动入口](main/main.cc) · [配网](main/network.cc) | 初始化外设、热点配网、保存网络和断线重连 |
| [CoreS3 硬件](main/boards/m5stack/core-s3) | 供电、I²C、音频、触摸和 LVGL 表情 |
| [音频](main/audio) | 单路采集，待机检测、回声消除、语音活动检测和 PCM 播放 |
| [桌宠业务](main/cubee) | 属性校验与执行、语音建会、LiveKit、会话退出和遥测 |
| [Cubee ESP SDK](third_party/cubee-sdk/components) | 出厂身份、离线配网、[MQTT 会话与命令回执](docs/mqtt-sdk.md)、版本快照、签名 OTA 和持续诊断日志 |
| [分区表](partitions.csv) · [依赖锁](dependencies.lock) | 固件布局和可重复构建依赖 |

先构建再跑主机测试，以便测试使用已下载的 cJSON。主机需要 Python 3、GCC/G++、OpenSSL 开发库和 libopus。注意检查输出中的跳过项。

```bash
python3 -m unittest discover -s scripts/tests -v
```

主机测试覆盖协议、音量回滚、重复唤醒、媒体关停、表情、身份写入边界等。硬件验收时还应依次验证首次配网、唤醒后第一句话、扬声器回声、静音重启、告别后再次唤醒和路由器断线恢复。再用测试设备验证日志开关、断网补报、A → B → A 升级和自检失败回滚。

## 来源与许可

项目代码采用 [MIT 许可](LICENSE)。板级和音频代码源自小智 ESP32，桌宠表情源自 DeskPet。自研 SDK 和第三方组件沿用各自许可，详见 [来源与改动说明](THIRD_PARTY.md)。
