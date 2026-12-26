#pragma once
#include "capture.h"
namespace quest {
// True when nothing but the capture pool refers to the frame or its surface.
// Do not use av_buffer_is_writable(): FFmpeg allocates VAAPI surfaces with
// AV_BUFFER_FLAG_READONLY, so it reports false even for an unshared surface.
inline bool reusable(const std::shared_ptr<Frame> &frame) {
    return frame.use_count() == 1 &&
        (!frame->hardware || av_buffer_get_ref_count(frame->hardware->buf[0]) == 1);
}
}
