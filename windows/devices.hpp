#pragma once
#include <string>

// Read current device metadata on a worker thread. No media streams are opened.
std::wstring display_info();
std::wstring audio_info();
void check_device_labels();
