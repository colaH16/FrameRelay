#pragma once

#include "cursor.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

namespace fr::cursor {

// AC-132/133. One per DXGI duplication. Never write a pointer into the
// persistent source texture. Blend in the existing pack dispatch instead.
class Desktop {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Constants {
        int32_t left, top;
        uint32_t width, height;
        uint32_t masked, reserved[3];
    };
    static_assert(sizeof(Constants) == 32);
    Ptr<ID3D11ComputeShader> shader;
    Ptr<ID3D11Buffer> constants;
    Ptr<ID3D11ShaderResourceView> view;
    std::vector<uint8_t> bytes;
    Shape shape;
    Layer layer;
    CursorStatus state = CursorApplied;

    template<class Duplication>
    HRESULT upload(Duplication* duplication, ID3D11Device* device, UINT size)
    {
        if (size > maxBytes) return E_INVALIDARG;
        bytes.resize(size);
        UINT used = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO desc{};
        const auto hr = duplication->GetFramePointerShape(size, bytes.data(), &used, &desc);
        if (FAILED(hr)) return hr;
        if (!used || used > size) return E_INVALIDARG;
        Kind kind;
        switch (desc.Type) {
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME: kind = Kind::mono; break;
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR: kind = Kind::color; break;
        case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR: kind = Kind::masked; break;
        default: return DXGI_ERROR_UNSUPPORTED;
        }
        if (!decode(shape, kind, desc.Width, desc.Height, desc.Pitch, {bytes.data(), used}))
            return E_INVALIDARG;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = shape.width;
        td.Height = shape.height;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        D3D11_SUBRESOURCE_DATA init{shape.pixels.data(), shape.width * 4, 0};
        Ptr<ID3D11Texture2D> texture;
        const auto created = device->CreateTexture2D(&td, &init, texture.GetAddressOf());
        if (FAILED(created)) return created;
        return device->CreateShaderResourceView(texture.Get(), nullptr, view.GetAddressOf());
    }

public:
    // Compile and allocate once per active driver. The regular conversion
    // shader remains valid if this optional path is unavailable.
    template<class Code>
    void initialize(ID3D11Device* device, Code getCode) noexcept
    {
        state = CursorFailed;
        try {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = sizeof(Constants);
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(device->CreateBuffer(&desc, nullptr, constants.GetAddressOf()))) return;
            auto* code = getCode();
            if (FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                    nullptr, shader.GetAddressOf()))) return;
            state = CursorApplied;
        } catch (...) {}
    }

    // Only access shape data while owning the duplication frame. A missing
    // update must keep the last visibility and position, even for a new image.
    template<class Duplication>
    HRESULT update(const DXGI_OUTDUPL_FRAME_INFO& frame, Duplication* duplication,
                   ID3D11Device* device, ID3D11DeviceContext* context, uint32_t screenW,
                   uint32_t screenH, bool& redraw) noexcept
    {
        if (!shader || !frame.LastMouseUpdateTime.QuadPart) return S_OK;
        const bool visible = frame.PointerPosition.Visible != FALSE;
        const auto size = frame.PointerShapeBufferSize;
        if (size) {
            view.Reset();
            HRESULT hr = E_FAIL;
            try { hr = upload(duplication, device, size); } catch (...) {}
            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED ||
                hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
                return hr;
            if (FAILED(hr)) view.Reset();
            state = hr == DXGI_ERROR_UNSUPPORTED ? CursorUnsupported :
                    view ? CursorApplied : CursorFailed;
        }
        if (visible && !view && state == CursorApplied) state = CursorFailed;
        const auto pos = visible ? frame.PointerPosition.Position : POINT{};
        redraw = layer.update(visible && view, pos.x, pos.y, size != 0,
                              shape.width, shape.height, screenW, screenH);
        if (redraw && layer.draw) {
            const Constants value{layer.left, layer.top, shape.width, shape.height,
                                  shape.masked ? 1u : 0u, {}};
            context->UpdateSubresource(constants.Get(), 0, nullptr, &value, 0, 0);
        }
        return S_OK;
    }

    CursorStatus status() const noexcept { return state; }

    ID3D11ComputeShader* bind(ID3D11DeviceContext* context, ID3D11ComputeShader* plain) const noexcept
    {
        if (!layer.draw) return plain;
        context->CSSetShaderResources(1, 1, view.GetAddressOf());
        context->CSSetConstantBuffers(1, 1, constants.GetAddressOf());
        return shader.Get();
    }

    void unbind(ID3D11DeviceContext* context) const noexcept
    {
        if (!layer.draw) return;
        ID3D11ShaderResourceView* empty = nullptr;
        context->CSSetShaderResources(1, 1, &empty);
    }
};
} // namespace fr::cursor
