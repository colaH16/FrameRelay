#pragma once
// Build 42, AC-163. Asks an installed Intel runtime about HEVC support. Never
// initializes an encoder, encodes, installs or searches for a library.
#include <iosfwd>

struct ID3D11Device;

namespace fr41 {

// 1920x1200 at 60 Hz, limited range BT.2020 PQ, 100 Mbps. 10 bits with is422
// asks for Y210 and RExt, 10 bits without it for P010 and Main10, 8 bits for
// NV12 and Main. The device needs video support and multithread protection.
// Returns "query_supported" only if the hardware accepts the request unchanged,
// otherwise a fixed token. That is no proof of the encoded output. One thread.
const char* query_vpl(ID3D11Device* device,unsigned depth,bool is422);

// Numeric "#" lines about the last query, bounded in number.
void write_vpl_diagnostics(std::ostream& out);

} // namespace fr41
