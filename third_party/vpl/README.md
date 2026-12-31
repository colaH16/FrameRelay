Intel VPL API headers
=====================

These are the unmodified headers required by `api/vpl/mfxvideo.h` and the MIT
license from [Intel libvpl v2.18.0](https://github.com/intel/libvpl/tree/614c133fb0996eb3058af8ad297cbe7c8db01b31/api/vpl).
The Windows executable embeds the license as resource 412. Builds 42 and 43
used the headers for ABI declarations only. Build 44 does not compile them.
No dispatcher or Intel runtime is bundled.
