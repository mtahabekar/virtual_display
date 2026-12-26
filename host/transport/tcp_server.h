#pragma once
#include "encoder/video_encoder.h"
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <sys/types.h>

namespace quest {
class TransportServer {
public:
    explicit TransportServer(uint16_t port);
    ~TransportServer();
    TransportServer(const TransportServer &) = delete;
    void publish(EncodedPacket packet);
    bool takeKeyframeRequest(int id) { return forceKeyframe.at(id).exchange(false); }
    uint16_t port() const { return boundPort; }
    uint64_t connections() const { return accepted.load(); }
    uint64_t droppedPackets() const { return dropped.load(); }
    uint64_t slowDisconnects() const { return slow.load(); }
    bool clientConnected() { std::lock_guard<std::mutex> lock(mutex); return connected && !disconnect; }
    bool clientReady(int selectedId);
private:
    void run();
    void wake();
    int listener = -1, wakeFd = -1;
    uint16_t boundPort = 0;
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::array<std::atomic<bool>, MonitorCount> forceKeyframe{};
    std::atomic<uint64_t> accepted{0}, dropped{0}, slow{0};
    std::mutex mutex;
    bool connected = false, disconnect = false;
    std::array<bool, MonitorCount> waitingForKeyframe{};
    std::array<bool, MonitorCount> sentKeyframe{};
    struct Packet {
        std::array<uint8_t, 32> header;
        std::vector<uint8_t> payload;
        size_t size() const { return header.size() + payload.size(); }
        ssize_t sendTo(int client, size_t offset);
    };
    std::deque<Packet> queue;
    size_t queuedBytes = 0;
};
}
