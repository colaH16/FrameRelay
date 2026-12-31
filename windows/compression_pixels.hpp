#pragma once
// AC-166. Decodes one synthetic picture in memory and reports how far it is from
// the encoder input. For the separate pixel mode only, never during a timed test.
// Use all functions from one thread. Nothing is captured, loaded or saved.
#include <iosfwd>

struct ID3D11Texture2D;

namespace fr41 {

// Discards the previous state. Call it first, before the encoder is opened.
void pixel_begin(bool nv12);

// Fills the caller's 1920x1200 NV12 or P010 default texture with the synthetic
// patch. Uses the immediate context. Index 0 comes first and also reads the
// texture back once to prove the upload. Later calls write the same patch again,
// which is needed only if the texture has changed. False must fail the run.
[[nodiscard]] bool pixel_reference(ID3D11Texture2D* planar,unsigned index);

// A PacketObserver. Keeps a bounded copy of the packet of frame 0 and ignores
// the others. An unusable packet is reported by pixel_compare and does not fail
// the encoder. False only without pixel_begin or without data.
bool pixel_packet(const unsigned char* data,unsigned bytes,unsigned index);

// Decodes and compares. Call it once, after the encoder is destroyed, with COM
// still initialized. Every line is "# token\t...\n", also after a failure.
// True: all differences were measured. This is not a verdict on the quality,
// for which there is no approved tolerance. False: undecided, see pixel_status.
//
//   pixel_status      ok, or the token of the first failure
//   pixel_request     bits, chroma format
//   pixel_sample      packets seen, bytes kept
//   pixel_decoder     decoders found, index used (-1 none), pictures, format
//                     changes, width and height of the decoded buffer
//   pixel_step_*      number, HRESULT
//   pixel_error_*     region, component (0 Y, 1 Cb, 2 Cr), bits of the unit,
//                     samples, different, signed sum, absolute sum, sum of
//                     squares, 99th percentile, maximum, newly clipped
//   pixel_quality     always -1, undecided
// Stages and regions: pixel_metrics.hpp.
[[nodiscard]] bool pixel_compare(std::ostream& out);

} // namespace fr41
