# CoreS3 的 MQTT 接入与 SDK 适配

本仓库使用 [Cubee ESP SDK 095b99b](https://github.com/cubeeAi/cubee-device-esp-idf/tree/095b99b2a073049aa259bcf3dbc048ec47240d5f) 的 `cubee_session` 和 `cubee_device`。下列适配仅在桌宠随附的源码中生效。更新共享 SDK 时先对照这份清单，再替换组件。

## 一台设备只创建一个会话

- [启动入口](../main/cubee/device_bootstrap.cc) 加载出厂身份、完成校时，注册 `writeProperty`、`ota.switch` 和语音响应回调。[网络任务](../main/network.cc) 回送 Wi-Fi 事件，调用 `cubee_session_service` 并执行 SDK 请求的 Wi-Fi 操作。
- SDK 负责 TLS、订阅、分片、消息校验、命令去重、回执重放、PUBACK 和退避。桌宠任务执行属性操作，异步动作结束后调用 `cubee_device_complete`。日志、OTA、遥测和语音请求通过 [同一发送入口](../main/cubee/transport.cc) 发送。
- 语音响应须同时匹配当前连接代次、`startVoiceSession` 和正在等待的 `reqId`。LiveKit 仍负责媒体。语音跟踪配置保留原有跨重启存储。

## 建议共享 SDK 支持的能力

| 位置 | CoreS3 如何使用 | 共享 SDK 建议 |
| --- | --- | --- |
| 两个组件的 CMake 和组件清单 | 本项目锁定 ESP-IDF 6.1 系列，使用 `espressif__mqtt`、`espressif__cjson` | 保留现有 5.5.3 支持，按 IDF 版本声明依赖并验证两种构建。桌宠的版本范围仅适用于本项目。 |
| `cubee_session/src/session.cpp` | 丢弃 retained 命令和响应，清掉残留分片，避免重连后触发历史控制 | 在交给协议层前过滤，覆盖完整消息和分片。 |
| `cubee_session_service` | 凭据或协议被拒、订阅未获 QoS 1 时，回收客户端后返回一次 `CUBEE_REJECTED`。桌宠暂停会话，重新启动语音后台时恢复。服务器暂不可用继续退避 | 让应用区分永久拒绝和临时断线。QoS 1 要求可作为产品策略。 |
| `cubee_message_t.root` | 诊断开关用 `cubee_log_parse` 读取已校验的完整信封 | 提供回调期间有效的只读根节点，或让日志解析器直接接受协议视图。异步任务只保留解析结果。 |
| `cubee_route_t.intent` | 同一 `reqId` 的相同属性和值可重放，修改属性或值则返回 `BAD_PAYLOAD`。重发时间变化不影响判断 | 提供可选的命令语义比较能力，保留未设置回调的使用方式。 |
| `cubee_result_t` | 用户取消正在进行的入房请求时返回 `CANCELLED` | 为普通异步命令补齐取消终态和序列化。 |
| `cubee_device_pending` | 有已接单的动作或未确认回执时，升级暂不占用设备 | 提供线程安全的待处理状态查询，避免重启丢失回执。 |

这些改动涉及结构体布局和枚举，升级时需同步重新编译调用方。正式合入共享 SDK 前还应检查其他产品的初始化方式和回执兼容性。

## 验证

先按 [README](../README.md) 构建以取得 cJSON。用 `python3 -m unittest discover -s scripts/tests -p 'test_cubee_*.py' -v` 运行相关主机测试。会话测试使用 SDK 实现和模拟 MQTT 驱动，覆盖新旧连接隔离、语音响应分片、保留消息、拒绝与恢复、回执重放。

实机还需验证首次连接和语音建会、断网后恢复、重复属性下发、日志开关，以及有未确认回执时触发 OTA。验证升级和回滚时使用测试设备。
