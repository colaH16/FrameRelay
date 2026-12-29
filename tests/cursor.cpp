#include "../windows/cursor.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "cursor failure at %d\n", __LINE__); std::abort(); } } while(false)

#if defined(_WIN32)
#include "../windows/desktop_cursor.hpp"
#include "../windows/pack_shader.hpp"
#include <d3dcompiler.h>
#include <cstring>

namespace {
using Microsoft::WRL::ComPtr;

// A synthetic DXGI shape source. No display, window or input device is used.
struct Shapes {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
    std::vector<uint8_t> bytes;

    HRESULT GetFramePointerShape(UINT size, void* data, UINT* used,
                                 DXGI_OUTDUPL_POINTER_SHAPE_INFO* shape)
    {
        if (size != bytes.size()) return E_FAIL;
        std::memcpy(data, bytes.data(), size);
        *used = size;
        *shape = info;
        return S_OK;
    }
};

ComPtr<ID3DBlob> compile(bool hdr, bool dense, bool cursor)
{
    using fr::capture::kShader;
    D3D_SHADER_MACRO macros[] = {{"HDR", hdr ? "1" : "0"},
                                 {"DRAW_POINTER", cursor ? "1" : "0"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> code, errors;
    const auto hr = D3DCompile(kShader, sizeof(kShader)-1, "pack", macros, nullptr,
        dense ? "main420" : "main", "cs_5_0",
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        code.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(hr) && errors)
        std::fwrite(errors->GetBufferPointer(), 1, errors->GetBufferSize(), stderr);
    CHECK(SUCCEEDED(hr));
    return code;
}

// Compare every output byte to a plain dispatch on an already merged image.
// 16 x 2 exercises v210 edge padding as well as the two packed-420 rows.
void pixels(ID3D11Device* d, ID3D11DeviceContext* ctx, bool hdr, bool dense)
{
    using Color = std::array<float,4>;
    using Image = std::array<Color,32>;
    constexpr Color white{1,1,1,1}, red{1,0,0,1};
    const Image clean{};
    const UINT bytes = dense ? 60u : 96u;
    ComPtr<ID3D11ComputeShader> plain;
    auto base = compile(hdr, dense, false);
    CHECK(SUCCEEDED(d->CreateComputeShader(base->GetBufferPointer(), base->GetBufferSize(),
                                          nullptr, plain.GetAddressOf())));
    fr::cursor::Desktop pointer;
    auto code = compile(hdr, dense, true);
    pointer.initialize(d, [&] { return code.Get(); });
    CHECK(pointer.status() == fr::CursorApplied);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 16;
    td.Height = 2;
    td.SampleDesc.Count = td.ArraySize = td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> source;
    ComPtr<ID3D11ShaderResourceView> view;
    CHECK(SUCCEEDED(d->CreateTexture2D(&td, nullptr, source.GetAddressOf())));
    CHECK(SUCCEEDED(d->CreateShaderResourceView(source.Get(), nullptr, view.GetAddressOf())));

    ComPtr<ID3D11Buffer> params, packed, staging;
    UINT values[]{16, 2, dense ? 1u : 3u, 0};
    D3D11_SUBRESOURCE_DATA init{values,0,0};
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(values);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    CHECK(SUCCEEDED(d->CreateBuffer(&bd, &init, params.GetAddressOf())));
    bd.ByteWidth = bytes;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    CHECK(SUCCEEDED(d->CreateBuffer(&bd, nullptr, packed.GetAddressOf())));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = bytes / 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    ComPtr<ID3D11UnorderedAccessView> uav;
    CHECK(SUCCEEDED(d->CreateUnorderedAccessView(packed.Get(), &ud, uav.GetAddressOf())));
    bd.BindFlags = bd.MiscFlags = 0;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(SUCCEEDED(d->CreateBuffer(&bd, nullptr, staging.GetAddressOf())));

    auto render = [&](const Image& image, bool overlay) {
        ctx->UpdateSubresource(source.Get(), 0, nullptr, image.data(), 16*sizeof(Color), 0);
        ctx->CSSetShader(overlay ? pointer.bind(ctx, plain.Get()) : plain.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, params.GetAddressOf());
        ctx->CSSetShaderResources(0, 1, view.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
        ctx->Dispatch(1, 1, 1);
        if (overlay) pointer.unbind(ctx);
        ctx->ClearState();
        ctx->CopyResource(staging.Get(), packed.Get());
        D3D11_MAPPED_SUBRESOURCE data{};
        CHECK(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &data)));
        std::vector<uint8_t> result(bytes);
        std::memcpy(result.data(), data.pData, bytes);
        ctx->Unmap(staging.Get(), 0);
        return result;
    };
    Shapes shapes;
    auto update = [&](LONG x, LONG y, bool visible, bool changed) {
        DXGI_OUTDUPL_FRAME_INFO f{};
        f.LastMouseUpdateTime.QuadPart = 1;
        f.PointerPosition = {{x,y}, visible ? TRUE : FALSE};
        f.PointerShapeBufferSize = changed ? static_cast<UINT>(shapes.bytes.size()) : 0;
        bool redraw = false;
        CHECK(pointer.update(f, &shapes, d, ctx, 16, 2, redraw) == S_OK);
        CHECK(redraw);
    };
    auto compare = [&](const Image& original, const Image& expected) {
        const auto with = render(original, true);
        CHECK(with == render(expected, false));
    };

    shapes.info = {DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 2, 1, 8, {1,0}};
    shapes.bytes = {0,0,255,255, 255,255,255,0};
    update(0,0,true,true);
    Image expected{};
    expected[0] = red;
    compare(clean, expected);
    update(15,1,true,false);
    expected = clean;
    expected[31] = red;
    compare(clean, expected);
    update(0,0,false,false);
    compare(clean, clean);

    shapes.info.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
    shapes.bytes = {0,0,255,0, 255,255,255,255}; // replace red, invert black
    update(5,0,true,true);
    expected = clean;
    expected[5] = red;
    expected[6] = white;
    compare(clean, expected);

    shapes.info = {DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 4, 2, 1, {}};
    shapes.bytes = {0x30, 0x50}; // black, white, unchanged, invert
    update(-1,0,true,true);
    Image original{};
    original[1] = red;
    original[2] = white;
    expected = clean;
    expected[0] = white;
    expected[1] = red;
    compare(original, expected);

    shapes.bytes.pop_back();
    update(1,0,true,true);
    CHECK(pointer.status() == fr::CursorFailed);
    compare(original, original);
    shapes.bytes.push_back(0x50);
    update(0,0,true,true);
    CHECK(pointer.status() == fr::CursorApplied);
}
} // namespace
#endif

int main()
{
    using namespace fr::cursor;
    struct FakeSession {
        mutable bool on = true;
        bool reject = false;
        void IsCursorCaptureEnabled(bool enabled) const { if (!reject) on = enabled; }
        bool IsCursorCaptureEnabled() const { return on; }
    } session;
    const auto present = [] { return true; };
    CHECK(configure_window(0, false, present) == fr::CursorUnsupported);
    CHECK(configure_window(session, false, [] { return false; }) == fr::CursorUnsupported);
    CHECK(session.on);
    CHECK(configure_window(session, false, present) == fr::CursorApplied && !session.on);
    CHECK(configure_window(session, true, present) == fr::CursorApplied && session.on);
    session.reject = true;
    CHECK(configure_window(session, false, present) == fr::CursorFailed && session.on);
    CHECK(configure_window(session, false, []() -> bool { throw 1; }) == fr::CursorFailed);

    Shape image;
    const std::array<uint8_t, 12> bgra{1,2,3,0, 4,5,6,255, 1,1,1,1};
    CHECK(decode(image, Kind::color, 2, 1, 12, bgra));
    CHECK(!image.masked && image.width == 2 && image.height == 1);
    CHECK(image.pixels[0] == 0x00010203 && image.pixels[1] == 0xff040506);
    CHECK(decode(image, Kind::masked, 2, 1, 12, bgra) && image.masked);
    CHECK(image.pixels[0] == 0x00010203 && image.pixels[1] == 0xff040506);
    CHECK(!decode(image, Kind::masked, 3, 1, 12, bgra));
    CHECK(decode(image, Kind::color, 3, 1, 12, bgra) && image.pixels[2] == 0x01010101);
    const std::array<uint8_t, 16> bits{
        0x30,0x80,0,0, 0x80,0,0,0, 0x50,0,0,0, 0x80,0,0,0
    };
    CHECK(decode(image, Kind::mono, 9, 4, 4, bits));
    CHECK(image.width == 9 && image.height == 2 && image.masked);
    CHECK(image.pixels[0] == 0 && image.pixels[1] == 0xffffff); // black and white
    CHECK(image.pixels[2] == 0xff000000 && image.pixels[3] == 0xffffffff); // keep and invert
    CHECK(image.pixels[8] == 0xff000000 && image.pixels[9] == 0xffffffff);
    CHECK(!decode(image, Kind::mono, 9, 3, 4, bits));
    CHECK(!decode(image, Kind::mono, 9, 4, 1, bits));
    CHECK(!decode(image, Kind::mono, 9, 4, 0, bits));
    CHECK(!decode(image, Kind::mono, 9, 4, 4, std::span(bits).first(15)));
    CHECK(!decode(image, Kind::color, 1, 1, UINT32_MAX, bits));
    CHECK(!decode(image, Kind::color, UINT32_MAX, 1, 1, bits));
    CHECK(!decode(image, Kind::color, 1, UINT32_MAX, 4, bits));
    CHECK(!decode(image, Kind::color, 0, 0, 0, {}));

    Layer l;
    CHECK(!l.update(false, 0, 0, true, 9, 2, 64, 32));
    CHECK(l.update(true, -8, -1, false, 9, 2, 64, 32) && l.draw);
    CHECK(!l.update(true, -8, -1, false, 9, 2, 64, 32));
    CHECK(l.update(true, -8, -1, true, 9, 2, 64, 32));
    CHECK(l.update(true, -9, -1, false, 9, 2, 64, 32) && !l.draw);
    CHECK(!l.update(true, INT32_MIN, INT32_MAX, false, 9, 2, 64, 32));
    CHECK(l.update(true, 63, 31, false, 9, 2, 64, 32) && l.draw);
    CHECK(l.update(true, 64, 31, false, 9, 2, 64, 32) && !l.draw);
    CHECK(l.update(true, 1, 2, false, 9, 2, 64, 32));
    CHECK(l.update(false, 1, 2, false, 9, 2, 64, 32) && !l.draw);
    CHECK(l.update(true, 2, 3, false, 9, 2, 64, 32));
    CHECK(l.update(true, 2, 3, true, 0, 0, 64, 32) && !l.draw);
#if defined(_WIN32)
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
                                 D3D11_SDK_VERSION, device.GetAddressOf(), nullptr,
                                 context.GetAddressOf()))) return 77;
    for (bool hdr : {false, true})
        for (bool dense : {false, true})
            pixels(device.Get(), context.Get(), hdr, dense);
#endif
}
