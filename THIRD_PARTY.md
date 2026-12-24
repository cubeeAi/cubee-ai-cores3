# 来源与改动说明

本仓库独立维护 CoreS3 固件，按文件保留各组件的版权与许可。原项目和第三方组件的提交历史未导入。应用入口、网络和板型选择已按单一设备重新整理。

## 应用与硬件

- [xiaozhi-esp32 · e076ac49](https://github.com/78/xiaozhi-esp32/tree/e076ac496e2d93dc3a2308a0491d745afe9489ab) 提供 CoreS3 板级驱动、音频采集和 AFE 的实现基础，保留 [MIT 声明](LICENSE)。本项目保留单板硬件流程，重写启动和配网，使用 Cubee 会话与 WakeNet。移除了上游多板选择、账号激活、其他服务协议、通用资源打包与摄像头功能。
- [DeskPet · 4d4ee5e](https://github.com/cubeeAi/deskpetv1/tree/4d4ee5ee0cd9b3bfb8cee87566c201483932dc8c) 使用 Apache-2.0。双眼运动与眨眼参考 DeskPet，保留 EDISON SCIENCE CORNER / ESCLABS 署名。本项目适配 CoreS3 的 LVGL 画布、四态表情和说话口型。

## Cubee ESP SDK

[SDK v0.4.0 · 1591393](https://github.com/cubeeAi/cubee-device-esp-idf/tree/1591393ab9cbef2d68bca7a2bafba4dc7599f79b) 采用 [Apache-2.0](third_party/cubee-sdk/LICENSE)。最初引入 [出厂身份](third_party/cubee-sdk/components/cubee_identity) 和 [Wi-Fi 配网](third_party/cubee-sdk/components/cubee_provisioning)。离线配网页源自上述 DeskPet 项目。

[SDK 095b99b](https://github.com/cubeeAi/cubee-device-esp-idf/tree/095b99b2a073049aa259bcf3dbc048ec47240d5f) 补充了 [版本快照](third_party/cubee-sdk/components/cubee_version)、[签名 OTA](third_party/cubee-sdk/components/cubee_ota) 和 [持续日志](third_party/cubee-sdk/components/cubee_log)，沿用 Apache-2.0。

本仓库针对 ESP-IDF 6.1 调整了组件依赖和 cJSON 名称，哈希及公钥曲线检查改用 PSA Crypto 接口。同一提交的 [协议核心](third_party/cubee-sdk/components/cubee_device)、[MQTT 会话](third_party/cubee-sdk/components/cubee_session) 和 [会话测试及驱动桩](third_party/cubee-sdk/tests) 也沿用 Apache-2.0。SDK 会话负责连接和回执，[升级适配](main/cubee/maintenance.cc) 和 [诊断任务](main/cubee/diagnostics.cc) 共用同一 MQTT 连接。[CoreS3 适配清单](docs/mqtt-sdk.md) 记录了命令去重、取消、升级互斥及连接策略的差异。更新 SDK 时需保留这些适配并复测签名、断电恢复、回滚和离线日志。

## 媒体组件

下列组件按本地路径引入，方便保留实时语音所需的兼容修改。其余托管组件的版本和来源见 [dependencies.lock](dependencies.lock)。

| 组件 | 许可 | 主要适配 |
| --- | --- | --- |
| [LiveKit ESP32 SDK 0.3.11](https://github.com/livekit/client-sdk-esp32/tree/fbf09edf27a504d82119f730a35bf00fa287f7c1) | [Apache-2.0](third_party/livekit/LICENSE.txt) | ESP-IDF 6、音频发布订阅、任务调度、心跳、关闭顺序和日志脱敏 |
| [av_render 1.0.0](https://github.com/espressif/esp-webrtc-solution/tree/dee0bbec0bc27de0816fda55c94f086cd8e7fb77) | [Espressif Modified MIT](third_party/av_render/LICENSE) | 解码格式、非阻塞下行、过期帧处理、清空与关闭确认 |
| [media_lib_utils 0.9.0](https://github.com/espressif/esp-webrtc-solution/tree/main/components/media_lib_utils) | [Espressif Modified MIT](third_party/media_lib_utils/LICENSE) | 数据队列和消息队列的非阻塞写入，详见 [补丁说明](third_party/media_lib_utils/CUBEE_PATCHES.md) |

两项 Espressif Modified MIT 许可限定用于乐鑫产品。WakeNet 模型由构建时下载的 `espressif/esp-sr` 提供，模型和预编译库沿用相应组件的许可，仓库不收录模型二进制。
