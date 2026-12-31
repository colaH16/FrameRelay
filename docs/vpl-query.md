# Windows build 42 · Intel oneVPL support query

The modes `vpl422`, `vpl420` and `vpl420-8` ask an Intel driver that is already installed whether it accepts one HEVC request. They call `MFXVideoENCODE_Query` only. No encoder is initialized and no frame is encoded. No other mode loads the runtime.

| Mode | Input | Requested output |
| --- | --- | --- |
| vpl422 | Y210, 10-bit 4:2:2 | HEVC RExt, 10-bit 4:2:2 |
| vpl420 | P010, 10-bit 4:2:0 | HEVC Main10 |
| vpl420-8 | NV12, 8-bit 4:2:0 | HEVC Main. 8-bit PQ, which is not HDR10 |

Each request uses 1920×1200 at 60 fps, 100 Mbps constant rate, GOP 60, no B frames, D3D11 video memory and limited range with color codes 9/16/9 (BT.2020, PQ, BT.2020 non-constant luminance).

## Which library is used

1. Read `DriverStorePathForVPL` from the software key of the present Intel display device with the same PCI device number.
2. Accept only a plain folder below `System32\DriverStore\FileRepository`. Reject links and any difference between the expected and the resolved path.
3. Load `libmfx64-gen.dll` from there. Its dependencies may come from that folder or System32 only.

The query does not search the application folder, the current folder, `PATH` or environment variables. It does not install or download anything. The path checks rely on the Windows permissions of the driver store. File signatures are not checked separately.

The runtime must then report exactly one Intel hardware implementation with D3D11 and the LUID of the selected adapter. The session must return the same D3D11 device and PCI device number.

`vpl420-8` needs integrated graphics. DXCore must report the adapter with the same LUID as integrated hardware before the runtime is loaded. The session's `MFXVideoCORE_QueryPlatform` must then report an integrated adapter too. A discrete or unknown type ends with `vpl_adapter_not_integrated`.

Limits of this identity check:

- A runtime that cannot list its implementations with extended device identities, including a valid LUID, is not used. This excludes legacy Media SDK runtimes. The result is a failed identity check, not proof of missing support.
- `QueryPlatform` identifies a device model by its PCI number, not one physical adapter. The LUID and the returned D3D11 device do that.
- Integrated is the value 0 in `vpl_platform_adapter_type`. A runtime that clears the field without filling it in looks the same, so this value alone proves nothing. It can only reject what DXCore accepted. A field that the runtime does not touch reads 65535, unknown.

## Reading the report

Only status `query_supported` with exit code 0 means that the runtime accepted every judged value unchanged and without a warning. **It does not prove the color signaling, picture quality or speed of an encoded stream.**

| Status | Meaning |
| --- | --- |
| vpl_query_unsupported | The runtime rejected this combination. Other combinations remain unknown |
| vpl_query_partial_acceleration | Part of the work would run in software |
| vpl_query_format_changed, vpl_query_color_changed | Accepted only with other values. See the fields |
| vpl_query_adjusted, vpl_query_warning | The runtime returned a warning |
| vpl_query_invalid_param, vpl_query_failed, vpl_query_device_failed, vpl_query_malformed | The query failed. Support is unknown |
| vpl_runtime_not_installed | No usable runtime entry or file. Support is unknown |
| Any other vpl_ status | A safety or identity check failed before the query, or cleanup failed. Support is unknown |

Lines with details are tab-separated:

~~~text
# vpl_NAME   VALUE
# vpl_query  PASS  STATUS  FORMAT_CHANGES  COLOR_CHANGES
# vpl_field  PASS  NAME  NEED  REQUESTED  RETURNED  CHANGE
~~~

- **PASS**: 0 is the real request. 1 repeats it without color information after a result other than `query_supported`. It only helps to locate the cause and never changes the status.
- **STATUS**: the original `mfxStatus` number. Negative values are errors, positive ones warnings.
- **NEED**: 0 left to the runtime and only reported, 1 format, 2 color.
- **CHANGE**: 0 same, 1 chosen by the runtime, 2 cleared to zero, 3 replaced.

After an error the runtime may leave returned values at zero. A cleared field is then a hint, not proof of the cause.

## Source

Structures and constants come from the [Intel VPL](https://github.com/intel/libvpl) API 2.18 headers under the [MIT license](../third_party/vpl/LICENSE). The Intel dispatcher is not used.
