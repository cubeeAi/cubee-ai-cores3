#pragma once
class Board;

// 联网成功后返回，配网模式保存凭据后重启。
void ConnectNetwork(Board& board);

#include <cubee_session.h>
// 完成首次校时后交接给唯一的 SDK 会话，网络任务负责客户端回收。
void UseCubeeSession(cubee_session_t* session, void (*on_rejected)());
void ResumeCubeeSession();
