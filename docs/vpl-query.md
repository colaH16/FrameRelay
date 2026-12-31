# Windows 0.1.38 build 44 · Intel oneVPL support query

**The query is disabled in this build.** The modes `vpl422`, `vpl420` and `vpl420-8` are still recognized. They stop before GPU initialization and before any search for or loading of an Intel runtime. The program does not retry, try another device or fall back to another API.

In a build 42 trial `vpl422` ended with an access violation. The cause is unknown. Disabling the query does not fix or explain that crash. It says nothing about HEVC, HDR or oneVPL support of any device.

## What you see

~~~powershell
.\Measure-Compression.ps1 -Mode vpl422 -Adapter 0
~~~

The script fails with `query_disabled` before starting a child or creating a report directory, even if placed beside an earlier build.

The build 44 executable, when invoked directly with `--compression-test vpl422 hdr 10 0` and redirected stdout, writes the following report and exits with code 1. Fields are tab-separated:

~~~text
# fr41	1
# status	query_disabled
# mode	vpl422
# hdr	1
# adapter	0
# vendor_device	0	0
# query_only	1
# timed_test	0
# requested_depth_chroma	10	422
# query_attempted	0
# query_support	unknown
# diagnostics_valid	0
index	scene	bytes	key	due_us	begin_us	done_us
~~~

- `query_disabled` is a decision of this build, not an answer from the device. Do not count it as unsupported or as a pass.
- `adapter` repeats the requested index. The adapter was not opened, so `vendor_device` stays 0.
- There are no `vpl_` lines and no rows. Standard error is empty, because no [stage](vpl-trace.md) was reached.
- Invalid arguments still end with code 2 and no report. Code 3 means that standard output is not redirected, code 6 that the report could not be written.

The [Media Foundation modes](compression-test.md) `hevc422`, `hevc420` and `hevc420-8` are separate and still available.

## Earlier builds

Builds 42 and 43 called the installed runtime directly. That code is no longer compiled into the executable. For reports from those builds see the [build 43 description](https://github.com/colaH16/FrameRelay/blob/3eb59920ebbb6b8e01d290cd6b772ad6df97e3d5/docs/vpl-query.md).
