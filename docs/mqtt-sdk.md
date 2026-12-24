# CoreS3 的 MQTT 接入

[共享 SDK](https://github.com/cubeeAi/cubee-device-esp-idf) 通过 Git 子模块 `third_party/cubee-sdk` 接入。固件提交记录 SDK 的精确版本。使用 `git submodule status` 查看当前版本，使用 `git submodule update --init --recursive` 恢复所需版本。

## 一台设备只创建一个会话

- [启动入口](../main/cubee/device_bootstrap.cc) 加载出厂身份、完成校时，注册 `writeProperty`、`ota.switch` 和语音响应回调。[网络任务](../main/network.cc) 回送 Wi-Fi 事件，调用 `cubee_session_service` 并执行 SDK 请求的 Wi-Fi 操作。
- SDK 负责 TLS、订阅、分片、消息校验、命令去重、回执重放、PUBACK 和退避。桌宠任务执行属性操作，异步动作结束后调用 `cubee_device_complete`。日志、OTA、遥测和语音请求通过 [同一发送入口](../main/cubee/transport.cc) 发送。
- 语音响应须同时匹配当前连接代次、`startVoiceSession` 和正在等待的 `reqId`。SDK 回调内读取 `root` 并提取建会字段，业务任务使用令牌前再次核对有效期。LiveKit 负责音频和普通数据包。语音跟踪配置保留原有跨重启存储。

## 桌宠选择的策略

- `cubee_session_create_with_policy` 开启保留消息过滤和 QoS 1 强制检查。凭据或订阅被拒后，网络任务暂停重试。用户重新启动语音后台时恢复。服务器暂不可用时继续退避。
- `cubee_device_register_command_with_intent` 为属性写入注册语义键。相同请求编号对应不同属性或值时返回 `BAD_PAYLOAD`。SDK 在同一条命令的校验和执行阶段复用 `intent`。诊断配置只解析一次，异步任务保留类别、开关和原始下发时间。
- 取消入房时返回 `CANCELLED`。升级前用 `cubee_device_pending` 检查未完成的动作和待确认的回执。

## 启动与降级

OTA 和 MQTT 借用同一次读取的出厂身份。首次启动和重新初始化 Wi-Fi 驱动时应用 SDK 的常供电低延迟策略。若设备拒绝关闭省电模式，记录错误并继续连接。

OTA 正常时由 SDK 上报版本。初始化失败时仍用 `cubee_version` 生成快照和报告，保留桌宠原有的 ELF 标识和复位原因。镜像摘要不可读时省略摘要，运行分区不可读时仅使用应用内描述。诊断日志与版本上报共用本次启动编号。

## 更新 SDK

在共享仓库完成 SDK 开发和测试。更新桌宠依赖时，在桌宠根目录运行 `git submodule update --remote third_party/cubee-sdk`，检查 `git diff --submodule=log`。执行 `idf.py reconfigure build` 和下面的验证后，提交子模块指针及必要的依赖锁文件变更。日常构建只使用固件锁定的提交。

## 验证

先按 [README](../README.md) 构建以取得 cJSON。用 `python3 -m unittest discover -s scripts/tests -p 'test_cubee_*.py' -v` 运行相关主机测试。会话测试使用 SDK 实现和模拟 MQTT 驱动，覆盖新旧连接隔离、语音响应分片、保留消息、拒绝与恢复、回执重放。

实机还需验证首次连接和语音建会、断网后恢复、重复属性下发、日志开关，以及有未确认回执时触发 OTA。验证升级和回滚时使用测试设备。
