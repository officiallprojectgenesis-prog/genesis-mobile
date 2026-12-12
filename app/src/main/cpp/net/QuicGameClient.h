#pragma once

#ifdef __ANDROID__
#include <jni.h>
#include <cstdint>
#include <memory>
#include <string>

namespace WorldRPG::Net {
class QuicGameClient {
public:
    static std::unique_ptr<QuicGameClient> Connect(JNIEnv* env, jobject activity,
                                                    const std::string& host, uint16_t port);
    ~QuicGameClient();
    // Zero during the handshake, positive when authenticated, negative on failure.
    int Status(std::string& error) const;
    // 1 with a message, 0 when empty, negative when closed. Returns 2 with *kind and *bits
    // set when the next message (up to 64 MiB) needs a larger buffer; poll again with
    // at least (bits + 7) / 8 bytes to receive it.
    int Poll(uint8_t* kind, uint32_t* bits, uint8_t* payload, int capacity);
    bool Send(uint8_t kind, uint32_t bits, const uint8_t* payload, uint8_t mode, uint8_t channel);
    // Application RTT estimate in ms (no NeonGame Ping export yet).
    int Ping() const;
private:
    struct Connection;
    explicit QuicGameClient(std::shared_ptr<Connection> conn);
    std::shared_ptr<Connection> connection;
};
}
#endif
