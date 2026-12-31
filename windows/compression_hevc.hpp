#pragma once
// Build 41. Hardware-only HEVC probe on the caller's D3D11 device.
#include <memory>
#include <chrono>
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

// 1920x1200 at 60 Hz, 10 bits per component. Use from one MTA thread, which must
// also be the only user of the immediate context during a call. Never falls back
// to software, another adapter, another chroma format or another bit depth.
class Encoder {
public:
    Encoder();
    ~Encoder();
    Encoder(const Encoder&)=delete;
    Encoder& operator=(const Encoder&)=delete;

    // p010 selects DXGI_FORMAT_P010 and Main10. Otherwise the input is
    // DXGI_FORMAT_Y210 and the output must be 10-bit 4:2:2 (RExt).
    // hdr selects BT.2020 PQ, otherwise BT.709. Both use limited range.
    bool open(ID3D11Device* device,bool hdr,bool p010);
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

} // namespace fr41
