#pragma once
// Builds 41 to 43. Hardware-only HEVC probe on the caller's D3D11 device.
#include <chrono>
#include <iosfwd>
#include <memory>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace fr41 {

struct Encoded {
    unsigned index; // Zero based presentation index of the source frame.
    unsigned bytes; // Size of the Annex B packet as delivered, start codes included.
    bool key;       // The picture is a random access point.
    std::chrono::steady_clock::time_point observed{};
};

// AC-166. Annex B data, bytes, frame index. Gets each packet unchanged once all
// checks of the stream passed for it. The data is valid only during the call.
// Parameter sets are in it only if the transform put them there; nothing is
// added. Returns false to fail the run. Its time counts against the 500 ms limits.
using PacketObserver = bool (*)(const unsigned char*, unsigned, unsigned);

// 1920x1200 at 60 Hz. Use from one MTA thread, which must also be the only user
// of the immediate context during a call. Never falls back to software, another
// adapter, another chroma format or another bit depth.
class Encoder {
public:
    Encoder();
    ~Encoder();
    Encoder(const Encoder&)=delete;
    Encoder& operator=(const Encoder&)=delete;

    // p010 selects DXGI_FORMAT_P010 and Main10. Otherwise the input is
    // DXGI_FORMAT_Y210 and the output must be 10-bit 4:2:2 (RExt).
    // hdr selects BT.2020 PQ, otherwise BT.709. Both use limited range.
    // nv12 (AC-162) is the explicit 8-bit PQ trial: DXGI_FORMAT_NV12 and Main.
    // It needs hdr, p010 and an Intel adapter, and is not HDR10.
    // candidate (AC-165) is the zero based position, up to 31, in the list of
    // hardware transforms of this adapter. It needs hdr, p010 and an Intel
    // adapter, and is never replaced by another transform. The position is valid
    // for this run only. -1 keeps the automatic selection of build 42.
    bool open(ID3D11Device* device,bool hdr,bool p010,bool nv12=false,int candidate=-1,
              PacketObserver observer=nullptr);
    void start_timing(std::chrono::steady_clock::time_point origin);
    void* wake_event() const;
    bool poll(std::vector<Encoded>& output);
    // Copies input on the GPU, so the caller can reuse it at once. Appends the
    // packets that are already complete, which may be none.
    bool push(ID3D11Texture2D* input,unsigned index,std::vector<Encoded>& output);
    // Drains and closes. Succeeds only if every frame produced one valid packet.
    bool finish(std::vector<Encoded>& output);
    // "ok", or a fixed ASCII token that names the failed step. The format of the
    // stream itself is verified with the first packet, not yet by open.
    const char* status() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// AC-161/162. Writes what the encoder of this process recorded, also after a
// failure or after its destruction. Every line is "# key\t...\n". Call it from
// the thread that used the encoder. Fields: docs/hevc-fields.md. False if there
// is no record or a note was dropped. Such a run must not pass.
[[nodiscard]] bool write_hevc_diagnostics(std::ostream& out);

} // namespace fr41
