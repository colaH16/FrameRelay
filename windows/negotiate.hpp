#pragma once
#include <winsock2.h>
#include "../common/handshake.hpp"

namespace fr {
// AC-012/013. The caller checks the peer at accept time. Revalidate the
// route before disclosing identity. v3 expects a media header immediately.
template<class CheckRoute, class Send>
bool negotiate(SOCKET fd, CheckRoute check, Send write)
{
    char greeting[sizeof(hello) - 1];
    constexpr int size = static_cast<int>(sizeof(greeting));
    if (recv(fd, greeting, size, MSG_WAITALL) != size)
        return false;
    const int proto = protocol(std::string_view(greeting, sizeof(greeting)));
    if (proto != 3 && proto != 4 && proto != 5 && proto != 6)
        return false;
    // v3 can return a framed route error immediately. v4 and later cannot send
    // a header before identity, and a failed route must reveal no identity.
    check(proto);
    if (proto >= 4) {
        constexpr auto id = identity(FR_VERSION, FR_BUILD);
        static_assert(id[0] != 0, "Version or build too long for sender identity");
        write(fd, id.data(), static_cast<int>(id.size()));
    }
    return true;
}
} // namespace fr
