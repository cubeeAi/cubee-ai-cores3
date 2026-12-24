#include "transport.h"
#include <atomic>
#include <cstring>

namespace cubee {
namespace {
std::atomic<cubee_session_t*> session{nullptr};
}
void BindSession(cubee_session_t* value) { session.store(value); }
uint64_t Session() { return cubee_session_ready(session.load()); }
cubee_device_t* Device() { return cubee_session_device(session.load()); }
cubee_status_t Send(uint64_t epoch, cubee_channel_t channel, const char* json, int qos,
                    uint64_t ticket) {
    return cubee_session_send(session.load(), epoch, channel, json, strlen(json), qos, ticket);
}
}  // namespace cubee
