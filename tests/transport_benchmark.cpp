// Optional microbenchmark. No compositor, GPU, decoder or headset involved.
#include "transport/tcp_server.h"
#include "encoder/annexb.h"
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <iostream>
#include <random>
#include <sys/socket.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;
static double elapsedUs(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

int main() {
    alarm(15);
    quest::TransportServer server(0);
    const int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(server.port());
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (client < 0 || connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
        perror("Loopback connection");
        return 1;
    }
    while (!server.clientConnected()) std::this_thread::yield();

    // 60 Mbps / 60 FPS. Exercise the parser separately from TCP delivery.
    std::vector<uint8_t> data(125000), wire(data.size() + 32), sps, pps;
    std::mt19937 random(42);
    for (auto &byte : data) byte = uint8_t(random());
    data[0] = data[1] = 0;
    data[2] = 1;
    data[3] = 0x41;
    auto start = Clock::now();
    for (int i = 0; i < 3000; ++i)
        if (quest::prepareAnnexB(data, sps, pps)) return 2;
    std::cout << "Annex-B scan mean " << elapsedUs(start) / 3000 << " us\n";

    std::vector<double> durations;
    for (int i = 0; i < 200; ++i) {
        quest::EncodedPacket packet{i % quest::MonitorCount, i, i < quest::MonitorCount, data};
        // Vary the gap so sends are not synchronized with any polling interval.
        std::this_thread::sleep_for(std::chrono::microseconds(100 + (i * 137) % 10000));
        start = Clock::now();
        server.publish(std::move(packet));
        if (recv(client, wire.data(), wire.size(), MSG_WAITALL) != ssize_t(wire.size())) return 3;
        durations.push_back(elapsedUs(start));
        if (!std::equal(data.begin(), data.end(), wire.begin() + 32)) return 4;
    }
    close(client);
    std::sort(durations.begin(), durations.end());
    std::cout << "Publish to complete receive, 200 packets of 125000 bytes, median "
              << (durations[99] + durations[100]) / 2 << " us, p95 " << durations[189] << " us\n";
}
