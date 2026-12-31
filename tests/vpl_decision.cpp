// AC-163: decisions of the oneVPL query, with fixed values. Needs no GPU,
// runtime or Windows. The query itself needs the real hardware.
#include "../windows/vpl_decision.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

// Unlike assert, this stays active when NDEBUG is defined.
#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                 \
            std::exit(1);                                                             \
        }                                                                             \
    } while (false)

using namespace fr41::vpl;

namespace {

void instances()
{
    CHECK(is_intel_instance(L"PCI\\VEN_8086&DEV_B080&SUBSYS_00000000&REV_04\\3&1&0&10", 0xB080));
    CHECK(is_intel_instance(L"pci\\ven_8086&dev_b080", 0xB080));
    CHECK(is_intel_instance(L"PCI\\VEN_8086&DEV_B080\\1", 0xB080));
    CHECK(!is_intel_instance(L"PCI\\VEN_8086&DEV_B081&REV_04", 0xB080));
    CHECK(!is_intel_instance(L"PCI\\VEN_10DE&DEV_B080&REV_04", 0xB080));
    CHECK(!is_intel_instance(L"ROOT\\VEN_8086&DEV_B080", 0xB080));
    CHECK(!is_intel_instance(L"X\\PCI\\VEN_8086&DEV_B080", 0xB080));
    CHECK(!is_intel_instance(L"PCI\\VEN_8086&DEV_B0801", 0xB080));
    CHECK(!is_intel_instance(L"PCI\\VEN_8086&DEV_B08", 0xB08));
    CHECK(!is_intel_instance(L"PCI\\VEN_8086&DEV_B0G0", 0xB080));
    CHECK(!is_intel_instance(L"", 0));
}

void folders()
{
    const std::wstring root = L"C:\\Windows\\system32\\DriverStore\\FileRepository";
    const auto good = [&](const wchar_t* rest) { return is_package_folder(root, root + rest); };
    CHECK(good(L"\\iigd_dch.inf_amd64_0123456789abcdef"));
    CHECK(good(L"\\iigd_dch.inf_amd64_0123456789abcdef\\"));
    CHECK(good(L"\\a\\b\\c\\d"));
    CHECK(is_package_folder(root, L"c:\\WINDOWS\\System32\\driverstore\\filerepository\\a.inf"));

    CHECK(!good(L""));
    CHECK(!good(L"\\"));
    CHECK(!good(L"\\\\"));
    CHECK(!good(L"Evil\\a"));
    CHECK(!good(L"\\a\\b\\c\\d\\e"));
    CHECK(!good(L"\\a\\\\b"));
    CHECK(!good(L"\\a\\\\"));
    CHECK(!good(L"\\.."));
    CHECK(!good(L"\\a\\..\\..\\b"));
    CHECK(!good(L"\\a\\."));
    CHECK(!good(L"\\a."));
    CHECK(!good(L"\\a/../b"));
    CHECK(!good(L"\\a:stream"));
    CHECK(!good(L"\\%TEMP%"));
    CHECK(!good(L"\\a b"));
    CHECK(!good(L"\\a\u00e9"));
    CHECK(!is_package_folder(root, L"C:\\Users\\Public\\iigd"));
    CHECK(!is_package_folder(root, L"\\\\server\\share\\iigd"));
    CHECK(!is_package_folder(root, L"\\\\?\\C:\\Windows\\system32\\DriverStore\\FileRepository\\a"));
    CHECK(!is_package_folder(root, L"iigd"));
    CHECK(!is_package_folder(root, L""));
    CHECK(!is_package_folder(L"", L"\\a"));
}

void identity()
{
    CHECK(is_device_text("b080/0", 128, 0xB080));
    CHECK(is_device_text("B080", 5, 0xB080));
    CHECK(!is_device_text("b080", 4, 0xB080)); // Not terminated.
    CHECK(!is_device_text("", 1, 0));
    CHECK(!is_device_text("/0", 3, 0));
    CHECK(!is_device_text("b081/0", 128, 0xB080));
    CHECK(!is_device_text("0xb080", 128, 0xB080));
    CHECK(!is_device_text("10000b080", 128, 0xB080)); // Too long, must not wrap.

    const Candidate good{true, true, true, true, true};
    CHECK(choose(&good, 0) == no_match);
    CHECK(choose(&good, 1) == 0);
    const Candidate twice[]{good, good};
    CHECK(choose(twice, 2) == ambiguous);
    const Candidate second[]{{true, true, true, true, false}, good};
    CHECK(choose(second, 2) == 1);
    const Candidate lacking[]{{false, true, true, true, true}, {true, false, true, true, true},
                              {true, true, false, true, true}, {true, true, true, false, true},
                              {true, true, true, true, false}};
    CHECK(choose(lacking, 5) == no_match);

    for (const int base : {2, 5, 6, 7}) CHECK(is_hardware_d3d11(0x300 | base));
    for (const int base : {0, 1, 3, 4, 8}) CHECK(!is_hardware_d3d11(0x300 | base));
    CHECK(!is_hardware_d3d11(2));      // Unknown interface.
    CHECK(!is_hardware_d3d11(0x202));  // Direct3D 9.
    CHECK(!is_hardware_d3d11(0x402));
    CHECK(!is_hardware_d3d11(0x10302));

    CHECK(allows_depth(8, media_integrated));
    for (const auto type : {media_discrete, media_unknown, 2u}) CHECK(!allows_depth(8, type));
    for (const auto type : {media_integrated, media_discrete, media_unknown}) CHECK(allows_depth(10, type));
}

void fields()
{
    CHECK(compare({"a", 10, 10, Need::format}) == Change::same);
    CHECK(compare({"a", 10, 8, Need::format}) == Change::modified);
    CHECK(compare({"a", 10, 0, Need::format}) == Change::zeroed);
    CHECK(compare({"a", 0, 1, Need::color}) == Change::modified); // Limited became full range.
    CHECK(compare({"a", 0, 51, Need::observe}) == Change::observed);

    const Field list[]{{"profile", 2, 1, Need::format}, {"transfer", 16, 0, Need::color},
                       {"matrix", 9, 9, Need::color},   {"level", 0, 51, Need::observe},
                       {"primaries", 9, 1, Need::color}};
    const auto n = count_changes(list, 5);
    CHECK(n.format == 1 && n.color == 2);
    CHECK(count_changes(list, 0).format == 0);

    CHECK(kbps(50'000, 2) == 100'000);
    CHECK(kbps(50'000, 0) == 50'000);
    CHECK(kbps(65'535, 65'535) == 4'294'836'225u);
}

void verdicts()
{
    const auto is = [](int status, Changes changes, const char* token) {
        return std::string(verdict(status, changes)) == token;
    };
    CHECK(is(0, {}, "query_supported"));
    CHECK(is(0, {1, 1}, "vpl_query_format_changed"));
    CHECK(is(0, {0, 1}, "vpl_query_color_changed"));
    CHECK(is(4, {}, "vpl_query_partial_acceleration"));
    CHECK(is(5, {}, "vpl_query_adjusted"));
    CHECK(is(-3, {}, "vpl_query_unsupported"));
    CHECK(is(-14, {}, "vpl_query_invalid_param"));
    CHECK(is(-15, {}, "vpl_query_invalid_param"));
    CHECK(is(-13, {}, "vpl_query_device_failed"));
    CHECK(is(-17, {}, "vpl_query_device_failed"));
    CHECK(is(-21, {}, "vpl_query_device_failed"));
    CHECK(is(-1, {}, "vpl_query_failed"));
    CHECK(is(7, {}, "vpl_query_warning"));
    // Nothing but a clean and unchanged answer counts as support.
    for (int status = -100; status <= 100; ++status)
        for (unsigned format = 0; format < 2; ++format)
            for (unsigned color = 0; color < 2; ++color)
                CHECK(is(status, {format, color}, supported) == (!status && !format && !color));
}

} // namespace

int main()
{
    instances();
    folders();
    identity();
    fields();
    verdicts();
}
