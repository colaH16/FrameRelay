# oneVPL stage trace (Windows build 43 only)

**Windows 0.1.38 build 44 writes no marks.** Its [query modes](vpl-query.md) stop before the first stage and leave stderr empty. An empty trace from build 44 is expected and is not evidence of a crash. The rest of this page helps to read traces saved with build 43.

In build 43 the modes `vpl422`, `vpl420` and `vpl420-8` write numeric marks to stderr while they run. If the process ends abnormally, the marks show how far it got. Other modes write no marks.

~~~text
SEQUENCE  STAGE  STATUS  TICKS
~~~

One tab-separated line per mark, with numbers only and no header:

- **SEQUENCE** starts at 1 and grows by 1. A gap means that lines were lost after they were written.
- **STATUS** is the result of a return mark, as listed below. At a start it is always 0 and means nothing.
- **TICKS** is the performance counter. `[Diagnostics.Stopwatch]::Frequency` on the same PC gives the ticks per second.

Ignore a last line without a line break.

## Stages

For stages 10 through 61 an even number is written right before a step, the next odd number right after it returned.

| Start | Return | Step | Status of the return |
| --- | --- | --- | --- |
| 1 | 2 | COM initialization | 0 when reached |
| 2 | 3 | GPU initialization | 0 when reached |
| 3 | 4 | Query and device health check | See stage 11 for the query result |
| 4 | 5 | GPU cleanup | 0 when reached |
| 5 | 6 | COM cleanup | 0 when reached |
| 7 | 8 | Report | 0 written, −1 write failed |
| 10 | 11 | Whole query with its cleanup | 0 only for `query_supported`, else -1 |
| 12 | 13 | D3D11 and DXGI checks of the device | HRESULT |
| 14 | 15 | Lookup of the driver folder | 0 or -1 |
| 16 | 17 | Opening and checking the runtime file | Windows error |
| 18 | 19 | Loading the runtime | Windows error |
| 20 | 21 | Check of the loaded path | 0 or -1 |
| 22 | 23 | Function lookup | Windows error |
| 24 | 25 | Listing the implementations | 0, or -1 for an empty or missing list |
| 26 | 27 | Release of one implementation entry | mfxStatus |
| 28 | 29 | Release of all entries after the 16th | First mfxStatus other than 0 |
| 30 | 31 | Listing the device identities | 0, or -1 for an empty or missing list |
| 32 | 33 | Release of one identity entry | mfxStatus |
| 34 | 35 | Release of all entries after the 16th | First mfxStatus other than 0 |
| 36 | 37 | Reading both lists and choosing an entry | 0 or -1 |
| 38 | 39 | MFXInitialize | mfxStatus |
| 40 | 41 | MFXQueryVersion | mfxStatus |
| 42 | 43 | MFXVideoCORE_SetHandle | mfxStatus |
| 44 | 45 | MFXVideoCORE_GetHandle | mfxStatus |
| 46 | 47 | MFXQueryIMPL | mfxStatus |
| 48 | 49 | MFXVideoCORE_QueryPlatform | mfxStatus |
| 50 | 51 | MFXVideoENCODE_Query, the real request | mfxStatus |
| 52 | 53 | The same without color, only after a result other than support | mfxStatus |
| 54 | 55 | Release of the device reference from GetHandle | Always 0, Release reports none |
| 56 | 57 | MFXClose | mfxStatus |
| 58 | 59 | GetDeviceRemovedReason | HRESULT |
| 60 | 61 | Unloading the runtime | Windows error |
| 62 | | Runtime kept loaded because MFXClose failed | mfxStatus of MFXClose |
| 99 | | A step was left without a result, for example by a C++ exception | Start number of that step |

- 0 is success. -1 also stands for a failed check that has no error number of its own, such as a call that reported success without a usable result. An `mfxStatus` of -1 is `MFX_ERR_UNKNOWN`, so read the two together with the stage.
- An HRESULT appears as a signed number. E_FAIL is -2147467259.
- Release marks repeat for each entry. The identities (32) are released before the implementations (26).
- A step can return normally and the query can still reject its values. The status line of the report has the reason.
- Steps that were not reached have no marks. After a failed check, cleanup marks still follow.

## Reading an abnormal end

- **Last mark is a start**: the process ended during that step. For example, 50 without 51 means that MFXVideoENCODE_Query did not return.
- **Last mark is a return**: the process ended after that step and before the next mark. Between 61 and 11 the query releases its own D3D11 and DXGI references.
- **99**: the step did not return normally. Nothing counts as its return.

**This locates the end. It does not prove the cause.** Memory that an earlier step damaged, a driver thread or another part of the process can end it later. If a repeat ends normally, the earlier crash is still unexplained.

## Limits

- Each mark is passed to Windows in one write before the step starts. It survives a crash or forced end of the process. A system crash or power loss can lose the last marks.
- Without stderr, or after the first failed write, no further marks are written. The capability result on stdout remains separate from trace integrity. The probe returns exit code 1 if the trace failed, even when the query succeeded. Such a trace says nothing about later steps.
- `2>nul` accepts every write, so the check cannot notice it.
- **Read stderr while the process runs.** A full pipe blocks the write and with it the query. A trace can exceed the 4 KB of a default pipe.
- Keep stderr apart from stdout. Merging them puts marks in front of the report.
- The writes add a little time to the query, which is not a performance test.
- The marks contain no paths, names, identifiers or addresses. The program writes no file of its own.
