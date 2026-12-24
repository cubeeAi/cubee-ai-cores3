# 来源与改动说明

本仓库独立维护 CoreS3 固件，按文件保留各组件的版权与许可。原项目和第三方组件的提交历史未导入。应用入口、网络和板型选择已按单一设备重新整理。

## 应用与硬件

- [xiaozhi-esp32 · e076ac49](https://github.com/78/xiaozhi-esp32/tree/e076ac496e2d93dc3a2308a0491d745afe9489ab) 提供 CoreS3 板级驱动、音频采集和 AFE 的实现基础，保留 [MIT 声明](LICENSE)。本项目保留单板硬件流程，重写启动和配网，使用 Cubee 会话与 WakeNet。移除了上游多板选择、账号激活、其他服务协议、通用资源打包与摄像头功能。
- [DeskPet · 4d4ee5e](https://github.com/cubeeAi/deskpetv1/tree/4d4ee5ee0cd9b3bfb8cee87566c201483932dc8c) 使用 Apache-2.0。双眼运动与眨眼参考 DeskPet，保留 EDISON SCIENCE CORNER / ESCLABS 署名。本项目适配 CoreS3 的 LVGL 画布、四态表情和说话口型。

## Cubee ESP SDK

[Cubee ESP SDK](https://github.com/cubeeAi/cubee-device-esp-idf) 采用 [Apache-2.0](third_party/cubee-sdk/LICENSE)。通过 [Git 子模块](third_party/cubee-sdk) 固定源码版本，身份、配网、协议、MQTT 会话、版本、OTA、诊断日志均使用同一提交。离线配网页面来源见 SDK 的 [第三方声明](third_party/cubee-sdk/THIRD_PARTY_NOTICES.md)。[接入说明](docs/mqtt-sdk.md) 记录了桌宠使用的可选策略和更新验证方法。

## 媒体组件

下列组件按本地路径引入，方便保留实时语音所需的兼容修改。其余托管组件的版本和来源见 [dependencies.lock](dependencies.lock)。

| 组件 | 许可 | 主要适配 |
| --- | --- | --- |
| [LiveKit ESP32 SDK 0.3.11](https://github.com/livekit/client-sdk-esp32/tree/fbf09edf27a504d82119f730a35bf00fa287f7c1) | [Apache-2.0](third_party/livekit/LICENSE.txt) | 适配 ESP-IDF 6，保留音频发布订阅、普通数据包、任务调度、心跳、关闭顺序和日志脱敏。移除视频、RPC、流式文件传输和 khash 依赖，保留线上的 protobuf 消息定义 |
| [av_render 1.0.0](https://github.com/espressif/esp-webrtc-solution/tree/dee0bbec0bc27de0816fda55c94f086cd8e7fb77) | [Espressif Modified MIT](third_party/av_render/LICENSE) | 保留音频解码、非阻塞下行、过期帧处理、清空与关闭确认。移除视频处理及未使用的 LCD、I²S 默认渲染器 |
| [media_lib_utils 0.9.0](https://github.com/espressif/esp-webrtc-solution/tree/main/components/media_lib_utils) | [Espressif Modified MIT](third_party/media_lib_utils/LICENSE) | 数据队列和消息队列的非阻塞写入，详见 [补丁说明](third_party/media_lib_utils/CUBEE_PATCHES.md) |

两项 Espressif Modified MIT 许可限定用于乐鑫产品。WakeNet 模型由构建时下载的 `espressif/esp-sr` 提供，模型和预编译库沿用相应组件的许可，仓库不收录模型二进制。
