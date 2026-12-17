// H.264 SPS rewriting for low-latency decoding: adds (or replaces) the VUI bitstream restriction so
// decoders know no frames are reordered and output each frame as soon as it's decoded. Without it,
// some hardware decoders (e.g. the Fire TV Stick's MediaTek) hold several frames back. Moonlight does the same.
#pragma once

#include <cstdint>
#include <vector>

namespace xs::h264 {

// `nal` is one SPS NAL unit without its start code (header byte first). Returns the rewritten NAL
// (no start code), or an empty vector if it couldn't be parsed.
std::vector<uint8_t> low_latency_sps(const uint8_t *nal, size_t size);

}  // namespace xs::h264
