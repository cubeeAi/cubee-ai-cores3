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
git clone https://github.com/cubeeAi/cubee-ai-cores3.git
cd cubee-ai-cores3
idf.py build
idf.py -p /dev/ttyACM0 flash
```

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
| [Cubee 会话](main/cubee) | MQTT 认证、属性指令、语音建会、LiveKit、会话退出和遥测 |
| [Cubee ESP SDK](third_party/cubee-sdk/components) | `cubee_identity` 读取只读身份，`cubee_provisioning` 提供离线页面和试连 |
| [分区表](partitions.csv) · [依赖锁](dependencies.lock) | 固件布局和可重复构建依赖 |

先构建再跑主机测试，以便测试使用已下载的 cJSON。主机需要 Python 3、GCC/G++、OpenSSL 开发库和 libopus。注意检查输出中的跳过项。

```bash
python3 -m unittest discover -s scripts/tests -v
```

主机测试覆盖协议、音量回滚、重复唤醒、媒体关停、表情、身份写入边界等。硬件验收时还应依次验证首次配网、唤醒后第一句话、扬声器回声、静音重启、告别后再次唤醒和路由器断线恢复。

## 来源与许可

项目代码采用 [MIT 许可](LICENSE)。板级和音频代码源自小智 ESP32，桌宠表情源自 DeskPet。自研 SDK 和第三方组件沿用各自许可，详见 [来源与改动说明](THIRD_PARTY.md)。
