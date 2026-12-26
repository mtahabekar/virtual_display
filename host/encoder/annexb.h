#pragma once
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>
namespace quest {
// FFmpeg hardware encoders emit complete Annex-B AUs. Cache parameter sets so
// every IDR sent on reconnect is independently decodable, without AVCC framing.
inline bool prepareAnnexB(std::vector<uint8_t> &au, std::vector<uint8_t> &sps, std::vector<uint8_t> &pps) {
    struct Nal { size_t start, header; };
    // Search for the terminating 01 byte in bulk. Keep just two boundaries
    // instead of allocating a list of NALs for every encoded picture.
    auto nextNal = [&](size_t from) -> Nal {
        for (size_t i = from + 2; i < au.size(); ++i) {
            const auto *one = static_cast<const uint8_t *>(std::memchr(au.data() + i, 1, au.size() - i));
            if (!one) break;
            i = size_t(one - au.data());
            if (au[i-1] || au[i-2]) continue;
            if (i + 1 == au.size()) throw std::runtime_error("Empty H264 NAL");
            return {i - (i >= from + 3 && !au[i-3] ? 3 : 2), i + 1};
        }
        return {au.size(), au.size()};
    };
    auto nal = nextNal(0);
    if (au.empty() || nal.start != 0) throw std::runtime_error("Hardware encoder did not emit Annex-B");
    bool idr = false, hasSps = false, hasPps = false, vcl = false;
    size_t afterAud = 0, afterSps = 0;
    while (nal.start < au.size()) {
        const auto next = nextNal(nal.header);
        if (next.start == nal.header) throw std::runtime_error("Empty H264 NAL");
        const auto type = au[nal.header] & 31;
        if (type == 9 && nal.start == 0) afterAud = next.start;
        if (type == 7 || type == 8) {
            if (vcl) throw std::runtime_error("Parameter set after H264 picture");
            auto &set = type == 7 ? sps : pps;
            set.assign(au.begin() + nal.start, au.begin() + next.start);
            (type == 7 ? hasSps : hasPps) = true;
            if (type == 7) afterSps = next.start;
        }
        idr |= type == 5;
        vcl |= type == 1 || type == 5;
        nal = next;
    }
    if (!vcl) throw std::runtime_error("Hardware packet contains no H264 picture");
    if (idr) {
        if (sps.empty() || pps.empty()) throw std::runtime_error("IDR lacks SPS/PPS");
        // Keep an access unit delimiter first, then SPS before its dependent PPS.
        if (!hasSps && !hasPps) {
            std::vector<uint8_t> prefix;
            prefix.reserve(sps.size() + pps.size());
            prefix.insert(prefix.end(), sps.begin(), sps.end());
            prefix.insert(prefix.end(), pps.begin(), pps.end());
            au.insert(au.begin() + afterAud, prefix.begin(), prefix.end());
        } else if (!hasSps) {
            au.insert(au.begin() + afterAud, sps.begin(), sps.end());
        } else if (!hasPps) {
            au.insert(au.begin() + afterSps, pps.begin(), pps.end());
        }
    }
    return idr;
}
}
