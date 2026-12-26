#include "encoder/devices.h"
#include "encoder/annexb.h"
#include "capture/latest.h"
#include "capture/layout.h"
#include "capture/reuse.h"
#include "watchdog.h"
#include <iostream>
#include <tuple>
#include <unistd.h>
void require(bool ok) { if (!ok) throw std::runtime_error("Assertion failed"); }
int main() {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("quest-gpu-test-" + std::to_string(getpid()));
    try {
        require(quest::encoderCandidates("auto", false) == std::vector<std::string>{"intel-vaapi"});
        require(quest::encoderCandidates("auto", true) == std::vector<std::string>({"intel-vaapi", "nvenc"}));
        require(quest::encoderCandidates("intel-vaapi", true).size() == 1);
        bool rejected = false;
        try { quest::encoderCandidates("x264", true); } catch (...) { rejected = true; }
        require(rejected);
        for (auto spec : {std::pair{"renderD140", "0x10de"}, std::pair{"renderD151", "0x8086"}}) {
            fs::create_directories(root / "sys" / spec.first / "device");
            std::ofstream(root / "sys" / spec.first / "device/vendor") << spec.second;
        }
        require(quest::intelRenderNode({}, (root/"sys").string(), (root/"dev").string()) == (root/"dev/renderD151").string());
        rejected = false;
        try { quest::intelRenderNode((root/"dev/renderD140").string(), (root/"sys").string(), (root/"dev").string()); }
        catch (...) { rejected = true; }
        require(rejected);
        std::vector<uint8_t> sps, pps, first{0,0,0,1,0x67,42,0,0,1,0x68,42,0,0,1,0x65,42};
        require(quest::prepareAnnexB(first, sps, pps));
        std::vector<uint8_t> reconnect{0,0,1,0x65,43};
        require(quest::prepareAnnexB(reconnect, sps, pps));
        std::vector<uint8_t> freshSps, freshPps;
        require(quest::prepareAnnexB(reconnect, freshSps, freshPps));
        require(!freshSps.empty() && !freshPps.empty());
        const std::vector<uint8_t> delimited{0,0,1,9,16, 0,0,0,1,0x67,42, 0,0,1,0x68,42, 0,0,1,0x65,43};
        for (auto partial : {std::vector<uint8_t>{0,0,1,9,16, 0,0,1,0x65,43},
                             std::vector<uint8_t>{0,0,1,9,16, 0,0,0,1,0x67,42, 0,0,1,0x65,43},
                             std::vector<uint8_t>{0,0,1,9,16, 0,0,1,0x68,42, 0,0,1,0x65,43}}) {
            require(quest::prepareAnnexB(partial, sps, pps) && partial == delimited);
        }
        for (auto malformed : {std::vector<uint8_t>{}, std::vector<uint8_t>{1,0,0,1,0x41},
                               std::vector<uint8_t>{0,0,1,0x41,42,0,0,1},
                               std::vector<uint8_t>{0,0,1,0,0,1,0x41}}) {
            rejected = false;
            try { quest::prepareAnnexB(malformed, sps, pps); } catch (const std::runtime_error &) { rejected = true; }
            require(rejected);
        }
        std::vector<uint8_t> predictive{0,0,1,0x41,42};
        require(!quest::prepareAnnexB(predictive, sps, pps));
        std::deque<int> raw{1,2}; uint64_t dropped = 0;
        require(quest::takeLatest(raw, dropped) == 2 && dropped == 1 && raw.empty());
        require(quest::takeLatest(raw, dropped) == 0 && dropped == 1);
        require(quest::checkedStride(0, 0, 16, 16, 8, 2) == 8);
        require(quest::checkedStride(12, 4, 20, 24, 8, 2) == 12);
        for (auto layout : {std::tuple{12, 4, 19}, std::tuple{12, 5, 20}, std::tuple{7, 0, 24},
                            std::tuple{-1, 0, 24}, std::tuple{INT32_MAX, 0, 24}}) {
            const auto [stride, offset, size] = layout;
            rejected = false;
            try { quest::checkedStride(stride, offset, size, 24, 8, 2); }
            catch (const std::runtime_error &) { rejected = true; }
            require(rejected);
        }
        // VAAPI surfaces are allocated read-only, yet must return to the pool.
        std::shared_ptr<AVFrame> surface(av_frame_alloc(), [](AVFrame *f) { av_frame_free(&f); });
        surface->buf[0] = av_buffer_create(static_cast<uint8_t *>(av_malloc(1)), 1, nullptr, nullptr, AV_BUFFER_FLAG_READONLY);
        require(surface->buf[0] && !av_buffer_is_writable(surface->buf[0]));
        auto pooled = std::make_shared<quest::Frame>();
        require(quest::reusable(pooled));
        pooled->hardware = surface;
        require(quest::reusable(pooled));
        auto *encoderReference = av_buffer_ref(surface->buf[0]);
        require(!quest::reusable(pooled));
        av_buffer_unref(&encoderReference);
        require(quest::reusable(pooled));
        const quest::Sample queued = pooled;
        require(!quest::reusable(pooled));
        quest::Watchdog watchdog;
        const auto now = quest::Watchdog::Clock::now();
        require(!watchdog.expired(now));
        watchdog.expect(std::chrono::seconds(1), now);
        require(!watchdog.expired(now + std::chrono::milliseconds(999)));
        require(watchdog.expired(now + std::chrono::milliseconds(1001)));
        watchdog.expect(std::chrono::seconds(5), now);
        require(!watchdog.expired(now + std::chrono::seconds(2)));
        watchdog.finish();
        require(!watchdog.expired(now + std::chrono::hours(1)));
        fs::remove_all(root); return 0;
    } catch (const std::exception &e) { fs::remove_all(root); std::cerr << e.what() << '\n'; return 1; }
}
