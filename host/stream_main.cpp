#include "capture/capture.h"
#include "encoder/video_encoder.h"
#include "transport/tcp_server.h"
#include "watchdog.h"
#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcess>
#include <QSaveFile>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>

namespace {
volatile sig_atomic_t interrupted = 0;
void stop(int) { interrupted = 1; }
using Clock = std::chrono::steady_clock;
// Driver and CUDA initialization can be slow; a running worker loops at least
// every 250 ms, so ten seconds also leaves room for a GPU reset to recover.
constexpr auto StartupLimit = std::chrono::seconds(30), StallLimit = std::chrono::seconds(10);
// CPU capture costs a third of the frame rate, so restart DMA-BUF capture first.
// Failures count as consecutive unless capture ran for HealthyCapture between them.
constexpr int DmaBufAttempts = 3;
constexpr auto HealthyCapture = std::chrono::seconds(60);
std::mutex logs;
void log(const QString &line) { std::lock_guard<std::mutex> lock(logs); std::cerr << line.toStdString() << '\n'; }
}
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    av_log_set_level(AV_LOG_WARNING);
    QCommandLineParser parser;
    parser.setApplicationDescription("Two KWin/PipeWire hardware H.264 streams (Intel VAAPI / NVENC)");
    parser.addHelpOption();
    parser.addOption({"monitor", "Monitor ID (0-based), or all", "id", "all"});
    parser.addOption({"seconds", "Duration in seconds, 0 runs until stopped", "seconds", "0"});
    parser.addOption({"output", "Directory for independent H.264 files and statistics", "directory", "artifacts/streams"});
    parser.addOption({"bitrate", "Target Mbps per monitor (VBR, capped at this rate)", "mbps", "24"});
    parser.addOption({"listen", "TCP port on 127.0.0.1; 0 disables transport", "port", "0"});
    parser.addOption({"no-record", "Do not write video files; keep statistics and TCP output only"});
    parser.addOption({"laptop-off-when-connected", "Switch physical displays off while a headset client is connected"});
    parser.addOption({"encoder", "auto, intel-vaapi, intel-qsv (reserved), nvenc", "backend", "auto"});
    parser.addOption({"allow-nvenc-fallback", "Permit auto to use NVIDIA if Intel initialization fails"});
    parser.addOption({"intel-render-node", "Optional Intel render device (vendor validated)", "path"});
    parser.addOption({"capture-memory", "auto (prefer Intel DMA-BUF), cpu, dmabuf", "mode", "auto"});
    parser.addOption({"no-kwin-frame-limit", "Ask KWin 5.27 to skip its screencast frame limiter (see docs/intel-host.md)"});
    parser.addOption({"gop", "GOP in frames (1..600)", "frames", "60"});
    parser.addOption({"vbv-ms", "Rate-control buffer in milliseconds (10..1000)", "ms", "50"});
    parser.process(app);
    std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
    try {
        quest::EncoderOptions encoderOptions;
        encoderOptions.backend = parser.value("encoder").toStdString();
        encoderOptions.renderNode = parser.value("intel-render-node").toStdString();
        encoderOptions.allowNvencFallback = parser.isSet("allow-nvenc-fallback");
        encoderOptions.gop = parser.value("gop").toInt();
        encoderOptions.vbvMs = parser.value("vbv-ms").toInt();
        const auto memory = parser.value("capture-memory");
        if (memory != "auto" && memory != "cpu" && memory != "dmabuf") throw std::runtime_error("Invalid capture-memory");
        bool secOk, rateOk, portOk, idOk = true;
        const int seconds = parser.value("seconds").toInt(&secOk), rate = parser.value("bitrate").toInt(&rateOk);
        const auto selection = parser.value("monitor");
        const int port = parser.value("listen").toInt(&portOk);
        const int selectedId = selection == "all" ? -1 : selection.toInt(&idOk);
        if (selection != "all") idOk = idOk && selectedId >= 0 && selectedId < quest::MonitorCount;
        if (!secOk || seconds < 0 || !rateOk || rate < 1 || rate > 150 || !portOk || port < 0 || port > 65535 ||
            !idOk)
            throw std::runtime_error("Invalid duration, bitrate, listen port or monitor selection");
        QDir directory(parser.value("output"));
        if (!QDir().mkpath(directory.path())) throw std::runtime_error("Cannot create output directory");
        QLockFile outputLock(directory.filePath("stream.lock"));
        outputLock.setStaleLockTime(0);
        if (!outputLock.tryLock()) throw std::runtime_error("Another stream process owns this output directory");
        const auto monitors = quest::discoverMonitors(quest::defaultStatePath());
        std::unique_ptr<quest::TransportServer> transport;
        if (port) {
            transport = std::make_unique<quest::TransportServer>(uint16_t(port));
            log(QString("[transport] listening on 127.0.0.1:%1").arg(port));
        }
        const bool record = !parser.isSet("no-record");
        const bool frameLimit = !parser.isSet("no-kwin-frame-limit");
        std::atomic<bool> failed{false};
        std::vector<std::thread> workers;
        std::atomic<int> activeWorkers{0};
        std::array<QJsonObject, quest::MonitorCount> reports;
        std::array<quest::Watchdog, quest::MonitorCount> watchdogs;
        const auto epoch = Clock::now();
        // A failure creating the second worker must stop and join the first
        // before any of the state it references is destroyed.
        struct WorkerGuard {
            std::vector<std::thread> &threads;
            std::atomic<bool> &failed;
            ~WorkerGuard() {
                for (auto &worker : threads) {
                    if (worker.joinable()) { failed = true; worker.join(); }
                }
            }
        } guard{workers, failed};
        for (const auto &m : monitors) {
            if (selectedId != -1 && selectedId != m.id) continue;
            ++activeWorkers;
            watchdogs[m.id].expect(StartupLimit);
            workers.emplace_back([&, m] {
                auto &watchdog = watchdogs[m.id];
                struct Done {
                    std::atomic<int> &count;
                    quest::Watchdog &watchdog;
                    ~Done() { watchdog.finish(); --count; }
                } done{activeWorkers, watchdog};
                try {
                    QFile file(directory.filePath(QString("quest-%1.h264").arg(m.id)));
                    if (record && !file.open(QIODevice::WriteOnly)) throw std::runtime_error("Cannot open H.264 output");
                    quest::VideoEncoder encoder(m.id, rate, [&](quest::EncodedPacket packet) {
                        if (record && file.write(reinterpret_cast<const char *>(packet.bytes.data()), packet.bytes.size()) != qint64(packet.bytes.size()))
                            throw std::runtime_error("H.264 output write failed");
                        if (transport) transport->publish(std::move(packet));
                    }, encoderOptions);
                    log(QString("[encoder:%1] %2 device=%3, H264 2560x1440, target 60 FPS, %4 Mbps")
                        .arg(m.id).arg(QString::fromStdString(encoder.name())).arg(QString::fromStdString(encoder.device())).arg(rate));
                    auto converter = memory == "cpu" ? nullptr : encoder.dmaConverter();
                    if (memory == "dmabuf" && !converter) throw std::runtime_error("DMA-BUF capture requires Intel VAAPI");
                    std::unique_ptr<quest::CaptureSession> capture;
                    log(QString("[capture:%1] node=%2 serial=%3").arg(m.id).arg(m.node).arg(m.serial));
                    auto started = Clock::now(), lastLog = started, attemptStarted = started;
                    uint64_t earlierCaptured = 0, earlierDropped = 0;
                    uint64_t previousCapture = 0, previousEncoded = 0, previousBytes = 0;
                    double previousLatencyMs = 0;
                    uint64_t consumed = 0;
                    uint64_t repeated = 0, sourceTimestampRepeats = 0;
                    int64_t previousSourcePts = -1;
                    quest::Sample lastSample;
                    bool attemptProduced = false;
                    int dmaFailures = 0;
                    auto capturedTotal = [&] { return earlierCaptured + (capture ? capture->captured() : 0); };
                    auto droppedTotal = [&] { return earlierDropped + (capture ? capture->dropped() : 0); };
                    auto lastSubmit = started;
                    bool forcePending = false;
                    while (!interrupted && !failed && (seconds == 0 || Clock::now() - started < std::chrono::seconds(seconds))) {
                        watchdog.expect(StallLimit);
                        quest::Sample sample;
                        try {
                            if (!capture) {
                                attemptStarted = Clock::now(); attemptProduced = false;
                                capture = std::make_unique<quest::CaptureSession>(m, converter, memory == "dmabuf",
                                    frameLimit || dmaFailures > 0); // retries use the ordinary request
                            }
                            sample = capture->next();
                            attemptProduced |= bool(sample);
                            if (!attemptProduced && Clock::now() - attemptStarted > std::chrono::seconds(10))
                                throw std::runtime_error("No captured frames after 10 seconds");
                        }
                        catch (const std::exception &e) {
                            if (!converter) throw;
                            if (Clock::now() - attemptStarted > HealthyCapture) dmaFailures = 0;
                            const bool retry = ++dmaFailures < DmaBufAttempts;
                            if (!retry && memory == "dmabuf") throw;
                            log(QString("[capture:%1] Intel DMA-BUF capture failed: %2; %3").arg(m.id).arg(e.what())
                                .arg(retry ? "restarting it" : "using CPU capture until streaming restarts"));
                            earlierCaptured = capturedTotal();
                            earlierDropped = earlierCaptured - consumed;
                            capture.reset(); // settle outstanding GPU reads before reusing the converter
                            if (!retry) converter.reset();
                            // lastSample is host-owned: it covers static repeats meanwhile.
                            continue;
                        }
                        if (transport) forcePending |= transport->takeKeyframeRequest(m.id);
                        const bool repeat = !sample && lastSample && (forcePending || Clock::now() - lastSubmit >= std::chrono::seconds(1));
                        if (sample || repeat) {
                            quest::MappedFrame frame(sample ? sample : lastSample);
                            // A common monotonic host timeline is used on the wire.
                            // It timestamps sample consumption, not GPU render time.
                            const auto pts = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - epoch).count();
                            encoder.encode(frame, forcePending, pts);
                            lastSubmit = Clock::now(); forcePending = false;
                            if (sample) {
                                if (frame.ptsUs <= previousSourcePts) ++sourceTimestampRepeats;
                                previousSourcePts = frame.ptsUs;
                                ++consumed; lastSample = std::move(sample);
                            } else ++repeated;
                        }
                        const auto now = Clock::now();
                        const double interval = std::chrono::duration<double>(now - lastLog).count();
                        if (interval >= 2) {
                            const auto captured = capturedTotal();
                            // Mean over this interval; a mean since startup hides later slowdowns.
                            const auto encodedNow = encoder.frames - previousEncoded;
                            const double latencyMs = encodedNow ? (encoder.latencyTotalMs - previousLatencyMs) / encodedNow : 0;
                            log(QString("[stream:%1] capture=%2 FPS encode=%3 FPS %4 Mbps queue_dropped=%5 encode_latency=%6 ms")
                                .arg(m.id).arg((captured-previousCapture)/interval, 0, 'f', 1)
                                .arg(encodedNow/interval, 0, 'f', 1)
                                .arg((encoder.bytes-previousBytes)*8e-6/interval, 0, 'f', 2)
                                .arg(droppedTotal()).arg(latencyMs, 0, 'f', 2));
                            previousCapture=captured; previousEncoded=encoder.frames; previousBytes=encoder.bytes; lastLog=now;
                            previousLatencyMs=encoder.latencyTotalMs;
                        }
                    }
                    if (!lastSample) throw std::runtime_error("No video frames captured");
                    const auto captured = capturedTotal(), dropped = droppedTotal();
                    const double elapsed = std::chrono::duration<double>(Clock::now() - started).count();
                    encoder.flush();
                    if (record && !file.flush()) throw std::runtime_error("Could not flush output file");
                    if (!encoder.frames) throw std::runtime_error("Encoder produced no video packets");
                    reports[m.id] = {{"monitor_id", m.id}, {"output", m.output}, {"pipewire_serial", m.serial},
                        {"width", 2560}, {"height", 1440}, {"target_fps", 60}, {"codec", "h264"}, {"encoder", QString::fromStdString(encoder.name())},
                        {"capture_memory", capture && capture->usingDmaBuf() ? "dmabuf" : "cpu"},
                        {"seconds", elapsed}, {"capture_frames", qint64(captured)}, {"encoded_frames", qint64(encoder.frames)},
                        {"capture_fps", captured/elapsed}, {"encoded_fps", encoder.frames/elapsed},
                        {"queue_dropped", qint64(dropped)}, {"capture_pending_at_stop", qint64(captured > consumed + dropped ? captured-consumed-dropped : 0)},
                        {"timestamp_adjustments", qint64(encoder.timestampAdjustments)},
                        {"source_timestamp_nonmonotonic", qint64(sourceTimestampRepeats)}, {"static_repeat_frames", qint64(repeated)},
                        {"bitrate_mbps", encoder.bytes*8e-6/elapsed}, {"bytes", qint64(encoder.bytes)},
                        {"encode_latency_mean_ms", encoder.latencyTotalMs/encoder.frames}, {"encode_latency_max_ms", encoder.latencyMaxMs},
                        {"pipewire_keepalive_ms", 0}, {"host_static_repeat_ms", 1000},
                        {"note", "Encode latency includes CPU copy/upload to packet availability, not display-to-display latency. Capture FPS excludes host static repeats. Wire PTS timestamps host sample consumption. Upstream losses unknown."}};
                } catch (const std::exception &e) {
                    failed = true;
                    reports[m.id] = {{"monitor_id", m.id}, {"error", e.what()}};
                    log(QString("[stream:%1] ERROR %2").arg(m.id).arg(e.what()));
                }
            });
        }
        // Headset mode: after a client has stayed connected briefly, physical displays go
        // off; after it has been gone for a few seconds, or when streaming ends, they return.
        const bool headsetMode = transport && parser.isSet("laptop-off-when-connected");
        const auto helper = QCoreApplication::applicationDirPath() + "/quest-laptop-display";
        enum class DisplayState { On, Off, Recovering };
        auto display = DisplayState::On;
        bool lastConnected = false;
        auto changed = Clock::now(), retryAfter = changed;
        uint64_t connection = 0;
        auto setLaptop = [&](bool off) {
            const int code = QProcess::execute(helper, {off ? "off" : "on"});
            log(QString("[headset-mode] laptop display %1 (helper exit %2)").arg(off ? "off" : "on").arg(code));
            return code == 0;
        };
        while (activeWorkers > 0) {
            for (size_t id = 0; id < watchdogs.size(); ++id) {
                if (!watchdogs[id].expired()) continue;
                // The thread cannot be joined and may hold driver locks, so
                // skip destructors. systemd then starts a fresh process.
                log(QString("[stream:%1] ERROR worker stopped responding; exiting").arg(id));
                if (display != DisplayState::On) setLaptop(false);
                std::_Exit(1);
            }
            if (headsetMode) {
                const auto now = Clock::now();
                const bool connected = transport->clientReady(selectedId);
                const auto generation = transport->connections();
                if (connected != lastConnected || (connected && generation != connection)) {
                    lastConnected = connected;
                    connection = generation;
                    changed = retryAfter = now;
                }
                if (now >= retryAfter && !failed && !interrupted && connected && display == DisplayState::On &&
                    now - changed > std::chrono::milliseconds(1500)) {
                    // Even a failed disable can have changed a subset of outputs.
                    display = setLaptop(true) ? DisplayState::Off : DisplayState::Recovering;
                }
                if (display == DisplayState::Off && !connected && now - changed > std::chrono::seconds(4))
                    display = DisplayState::Recovering;
                if (display == DisplayState::Recovering && now >= retryAfter) {
                    if (setLaptop(false)) display = DisplayState::On;
                    retryAfter = Clock::now() + std::chrono::seconds(5);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (display != DisplayState::On && !setLaptop(false)) failed = true;
        for (auto &worker : workers) worker.join();
        QJsonArray results;
        for (const auto &r : reports) if (!r.isEmpty()) results.append(r);
        QJsonObject report{{"success", !failed.load()}, {"streams", results}};
        if (transport) report.insert("transport", QJsonObject{{"connections", qint64(transport->connections())},
            {"packets_skipped_or_discarded", qint64(transport->droppedPackets())},
            {"slow_client_disconnects", qint64(transport->slowDisconnects())}});
        const auto json = QJsonDocument(report).toJson();
        QSaveFile stats(directory.filePath("stats.json"));
        if (!stats.open(QIODevice::WriteOnly) || stats.write(json) != json.size() || !stats.commit())
            throw std::runtime_error("Cannot save stream statistics");
        std::cout << json.constData();
        return failed ? 1 : 0;
    } catch (const std::exception &e) { log(e.what()); return 1; }
}
