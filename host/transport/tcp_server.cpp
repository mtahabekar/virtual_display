#include "tcp_server.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <chrono>
#include <unistd.h>
#include <stdexcept>

namespace quest {
static constexpr size_t MaxPayload = 8 * 1024 * 1024;
static std::array<uint8_t, 32> packetHeader(const EncodedPacket &p)
{
    if (p.monitorId < 0 || p.monitorId >= MonitorCount || p.ptsUs < 0 || p.bytes.empty() || p.bytes.size() > MaxPayload)
        throw std::runtime_error("Invalid encoded packet");
    std::array<uint8_t, 32> result;
    const uint8_t prefix[] = {'Q', 'S', 'T', 'V', 1, 1, uint8_t(p.monitorId), 1};
    std::copy(std::begin(prefix), std::end(prefix), result.begin());
    size_t position = 8;
    auto put = [&](uint64_t value, int bytes) {
        for (int i = bytes - 1; i >= 0; --i) result[position++] = uint8_t(value >> (8*i));
    };
    put(2560, 2); put(1440, 2); put(60, 2); put(1, 2);
    put(p.ptsUs, 8); put(p.bytes.size(), 4); put(p.keyframe ? 1 : 0, 4);
    return result;
}
// Scatter/gather keeps the encoder's allocation intact, even across short
// writes. The offset counts bytes across both parts of the QSTV packet.
ssize_t TransportServer::Packet::sendTo(int client, size_t offset)
{
    iovec parts[2];
    msghdr message{};
    message.msg_iov = parts;
    if (offset < header.size()) {
        parts[message.msg_iovlen++] = {header.data() + offset, header.size() - offset};
        offset = 0;
    } else {
        offset -= header.size();
    }
    parts[message.msg_iovlen++] = {payload.data() + offset, payload.size() - offset};
    return sendmsg(client, &message, MSG_NOSIGNAL);
}

TransportServer::TransportServer(uint16_t port)
{
    listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) throw std::runtime_error("Cannot create TCP socket");
    const int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET; address.sin_port = htons(port); address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 || listen(listener, 1) < 0) {
        const auto reason = std::string(strerror(errno)); close(listener); throw std::runtime_error("TCP listen: " + reason);
    }
    socklen_t size = sizeof(address);
    getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size);
    boundPort = ntohs(address.sin_port);
    wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd < 0) { close(listener); throw std::runtime_error("Cannot create transport eventfd"); }
    try { worker = std::thread([this] { run(); }); }
    catch (...) { close(wakeFd); close(listener); throw; }
}
TransportServer::~TransportServer()
{
    stopping = true;
    wake();
    if (worker.joinable()) worker.join();
    close(wakeFd);
    close(listener);
}
void TransportServer::wake()
{
    // EAGAIN means a wakeup is already pending.
    while (eventfd_write(wakeFd, 1) < 0 && errno == EINTR) {}
}
bool TransportServer::clientReady(int selectedId)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!connected || disconnect) return false;
    if (selectedId >= 0) return sentKeyframe.at(selectedId);
    return std::all_of(sentKeyframe.begin(), sentKeyframe.end(), [](bool sent) { return sent; });
}
void TransportServer::publish(EncodedPacket p)
{
    Packet packet{packetHeader(p), std::move(p.bytes)};
    std::unique_lock<std::mutex> lock(mutex);
    if (!connected || disconnect) return;
    if (waitingForKeyframe[p.monitorId] && !p.keyframe) { ++dropped; return; }

    // Disconnect instead of silently dropping predictive H.264 frames.
    if (queue.size() >= 12 || queuedBytes + packet.size() > 16 * 1024 * 1024) {
        dropped += queue.size() + 1;
        disconnect = true;
        ++slow;
    } else {
        waitingForKeyframe[p.monitorId] = false;
        queuedBytes += packet.size();
        queue.push_back(std::move(packet));
        if (queue.size() > 1) return; // worker already has work
    }
    lock.unlock();
    wake();
}
void TransportServer::run()
{
    int client = -1;
    Packet pending{};
    size_t offset = 0;
    using Clock = std::chrono::steady_clock;
    auto progress = Clock::now();
    auto closeClient = [&] {
        if (client >= 0) close(client);
        client = -1; pending = {}; offset = 0;
        std::deque<Packet> discarded;
        std::lock_guard<std::mutex> lock(mutex);
        connected = false; disconnect = false; discarded.swap(queue); queuedBytes = 0;
        waitingForKeyframe.fill(true);
        sentKeyframe.fill(false);
    };
    while (!stopping) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (disconnect) { lock.unlock(); closeClient(); }
            else if (pending.payload.empty() && !queue.empty()) {
                pending = std::move(queue.front()); queue.pop_front();
                queuedBytes -= pending.size(); offset = 0;
                progress = Clock::now();
            }
        }
        const bool writing = !pending.payload.empty();
        pollfd fds[] = {{listener, POLLIN, 0}, {client, short(POLLIN | (writing ? POLLOUT : 0)), 0},
                        {wakeFd, POLLIN, 0}};
        int timeout = -1;
        if (writing) {
            const auto deadline = progress + std::chrono::seconds(2);
            const auto now = Clock::now();
            if (now >= deadline) { ++slow; closeClient(); continue; }
            timeout = int(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
        }
        if (poll(fds, 3, timeout) < 0) { if (errno == EINTR) continue; break; }
        if (stopping) break;
        if (fds[2].revents & POLLIN) {
            eventfd_t value;
            while (eventfd_read(wakeFd, &value) < 0 && errno == EINTR) {}
        }
        // This is a one-way protocol. EOF, errors and incoming data all end
        // the old connection before we process a simultaneous reconnect.
        if (fds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) closeClient();
        if (fds[0].revents & POLLIN) {
            int next = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (next >= 0) {
                if (client >= 0) close(next); // one client in the personal prototype
                else {
                    client = next;
                    const int yes = 1, bufferSize = 256 * 1024;
                    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                    setsockopt(client, SOL_SOCKET, SO_SNDBUF, &bufferSize, sizeof(bufferSize));
                    std::lock_guard<std::mutex> lock(mutex);
                    connected = true; waitingForKeyframe.fill(true);
                    for (auto &request : forceKeyframe) request = true;
                    ++accepted;
                }
            }
        }
        if (!pending.payload.empty() && (fds[1].revents & POLLOUT)) {
            const auto n = pending.sendTo(client, offset);
            if (n > 0) {
                offset += size_t(n); progress = Clock::now();
                if (offset == pending.size()) {
                    if (pending.header[31] & 1) { // QSTV keyframe flag
                        std::lock_guard<std::mutex> lock(mutex);
                        sentKeyframe[pending.header[6]] = true;
                    }
                    pending = {}; offset = 0;
                }
            } else if (n < 0 && errno != EAGAIN && errno != EINTR) { closeClient(); continue; }
        }
    }
    closeClient();
}
}
