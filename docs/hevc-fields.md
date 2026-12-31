# HEVC diagnostic fields (Windows 0.1.38 build 44)

`write_hevc_diagnostics` writes tab separated lines after a synthetic HEVC trial, also after a failure. AC-161, AC-162. Build 44 keeps the fields of build 43. The disabled [oneVPL query modes](vpl-query.md) write none of them.

They describe one run on one device. A rejected call or an absent list entry does not prove that the GPU lacks a format. A valid signal says nothing about picture quality, HDR10 static metadata or playback. Header bytes, device names and instance identifiers are not written.

`diagnostics_valid` is 1 only if the lines are well formed, a record exists and every `hevc_dropped` counter is 0. Otherwise the run cannot pass, even with status `ok`. Well-formed lines are still written, and `status` keeps the original reason. If the record cannot be allocated, the encoder is not opened and the status is `diagnostics_out_of_memory`.

Common columns:

- `hr`: original HRESULT in hexadecimal. Negative results have the top bit set.
- `attempt`: index of the hardware transform, `-1` before the first one.
- `phase`: `0` the measured sequence, `1` a separate clean instance after a rejected media type. Phase 1 never encodes.
- `-1` in a value column: not stated or not read. The `hr` next to it tells which.

| Key | Columns |
|---|---|
| `hevc_diagnostics` | format version, `1` if a record exists. `0` if the run ended before opening an encoder was tried, or without memory for the record |
| `hevc_request` | HDR, chroma (420/422), bits, `general_profile_idc` |
| `hevc_status` | final token, `opened` if the run ended without closing the encoder |
| `mft_enumeration` | hr, number of hardware HEVC transforms on the adapter |
| `mft_attempt` | attempt, adapter LUID (1 same, 0 not stated, -1 different), PCI vendor, codec API present, token |
| `mft_codec_<name>` | attempt, set hr, read back hr, reported value |
| `mft_step_<name>` | sequence number, attempt, phase, hr |
| `mft_test` | attempt, phase, direction (1 input, 0 output), omitted attribute, hr |
| `mft_type_<field>` | record, attempt, phase, source, hr, value, second value |
| `mft_available` | attempt, phase, direction, count, list cut (at 64 entries, or in phase 1 by the 5 s limit or a lost device), last hr, Y210, P010, NV12, HEVC entries |
| `mft_available_subtypes` | attempt, phase, direction, up to 32 FOURCC values |
| `hevc_sps` | record, attempt, source (0 in-band, 1 sequence header), repetitions, parse result, stage, token |
| `hevc_sps_format` | record, profile, compatibility flags, chroma, width, height, luma bits, chroma bits |
| `hevc_sps_color` | record, VUI present, video signal type present, colour description present, full range, primaries, transfer, matrix |
| `hevc_sps_verdict` | record, verdict of range, primaries, transfer, matrix |
| `hevc_signal_evidence` | 1 in-band, 2 sequence header only, 3 both, 0 none, -1 something was rejected or not recorded |
| `hevc_packets` | packets, key pictures, format changes |
| `hevc_dropped` | notes that did not fit: attempts, steps, types, lists, tests, SPS. Any value above 0 makes `diagnostics_valid` 0. Transforms after the eighth are counted here and not tried |

- `mft_test`: `MFT_SET_TYPE_TEST_ONLY`. Omitted attribute: -1 none (the exact request), 0 primaries, 1 transfer, 2 matrix, 3 range. Omissions are only tested in phase 1 and are never set.
- `mft_type` source: 0 requested output, 1 requested input, 2 current output, 3 current input, 4 output offered at a format change, 5 available output, 6 available input. The second value is the denominator or height of a pair. For a colour attribute it is the matching HEVC code, for the range the full range flag.
- FOURCC: Y210 `0x30313259`, P010 `0x30313050`, NV12 `0x3231564E`, HEVC `0x43564548`, 0 for a subtype without one.
- SPS parse result: 0 complete, 1 truncated (also an escape `00 00 03` at the very end), 2 invalid (also an escape before a byte above 3), 3 an extension that is not read (3D, screen content or reserved). Range and multilayer extensions are read. Stage is the last section read: 0 none, 1 profile, 2 picture, 3 coding, 4 colour, 5 complete.
- Verdict: 0 match, 1 missing, 2 explicitly unspecified, 3 reserved value, 4 mismatch.

HDR needs 9/16/9, limited range, and the requested chroma format, bit depth and size. An 8-bit result is "8-bit PQ", not HDR10.

SPS tokens, all of them failures: `sps_truncated`, `sps_malformed`, `sps_extension_unsupported`, `sps_missing`, `sps_{profile,chroma,depth,size,color}_mismatch`, `sps_color_invalid`, `sps_color_missing`, `sps_color_unspecified`, `color_unverified` (SDR only), `sps_signal_changed` (differs from an earlier SPS of the same source), `sps_source_conflict` (the stream and the sequence header disagree), `sequence_header_{framing,malformed,unreadable}`.

## Fixed candidates and pixel evidence (build 43 and later)

- `selected_candidate` gives the requested enumeration position. A pinned candidate can be entry 1 even when `mft_attempt` reports attempt 0.
- `mft_candidate` gives the position, initial and repeated enumeration sizes, stability, number of duplicate pairs, number of unresolved pairs and inventory verdict. Comparison codes are 1 for equal, 0 for different, −1 for unknown. Inventory 1 permits a distinct count within this enumeration, 0 indicates duplicates and −1 means incomplete evidence. Positions can change between runs. They never identify separate physical encoders on their own.
- `mft_candidate_relation` gives the selected and compared positions, then component, hardware URL and combined comparisons. Raw identifiers stay local to the process.
- `hevc_key_sets` gives key packets and counts of key packets containing VPS, SPS and PPS respectively. Parameter sets can remain active across later pictures.
- `pixel_probe` is 1 for the untimed sample. `pixel_status` describes the decoder check. `pixel_quality` stays −1 until visual evaluation, even when the sample succeeds.
- `pixel_error_*` reports region, component (Y, Cb, Cr as 0, 1, 2), unit depth, sample count, changed count, signed sum, absolute sum, sum of squares, p99 absolute error, maximum and newly clipped count. Regions 0 through 4 cover dark steps, gray ramp, highlights, color edges and a pre-quantized staircase. Separate chroma subsampling and depth conversion from the compression delta against the actual planar input. These measure one synthetic sample. They cannot predict temporal quality or game performance.

The synthetic reference starts from 10-bit 4:2:2 code values and uses co-sited 1–2–1 filtering and integer rounding. The timed RGB shaders use a 2×2 mean before quantization. Conversion counters describe the reference patch only. The codec delta uses the verified uploaded planes at their native depth. The independent decoder is an available synchronous Media Foundation decoder and is used only in the untimed check.
