#pragma once
#include <string>
#include "audio_codec.h"

// 外设由板型实现持有，主任务独占触摸轮询和提示状态。
class Board {
public:
    enum class Touch { None, Tap };
    virtual AudioCodec* GetAudioCodec() = 0;
    virtual Touch PollTouch() = 0;
    virtual void Show(const std::string& message) = 0;
    virtual ~Board() = default;
};
Board& GetBoard();
#define DECLARE_BOARD(T) \
    Board& GetBoard() {  \
        static T board;  \
        return board;    \
    }
