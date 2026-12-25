// Transcodes a WebM movie (VP8 / VP9 video, Opus / Vorbis audio) into what VN3DS plays
// (see video.h), on the PC or on the console itself:
//   full:   outBase.m1v (MPEG-1 I-frames, fitted to maxW x maxH, 24 fps) + audio
//   stills: key frames only (fast: the other frames are not decoded) as outBase_NNN.jpg
//           listed in outBase.stills, + audio
// Audio: Opus is copied into outBase.opus (Ogg), Vorbis is decoded to outBase.wav.
#pragma once
#include <memory>
#include <string>

#include "vfs.h"

namespace vn {

enum VideoMode { VIDEO_SKIP = 0, VIDEO_STILLS = 1, VIDEO_FULL = 2 };

// progress: 0..1 of this movie. Return false to cancel.
typedef bool (*TranscodeProgressFn)(void* user, float progress);

bool transcodeWebm(std::unique_ptr<Stream> in, const std::string& outBase, VideoMode mode, int maxW, int maxH,
                   TranscodeProgressFn progress, void* user, std::string& err);

}  // namespace vn
