// AC-065/066. Only the Split reader may change its own requested QoS.
// None of these values describe scheduler residency or effective priority.
#pragma once
#include <pthread.h>
#include <pthread/qos.h>
#include <cstdint>

namespace fr::rx {
enum class QoSState : uint8_t {
    Idle, Raised, AlreadyHigh, Unavailable, Rejected, Unverified, RestoreFailed
};

struct QoSValue {
    qos_class_t cls = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    bool operator==(const QoSValue &) const = default;
};

struct ThreadQoS {
    static bool read(QoSValue &v) noexcept {
        return pthread_get_qos_class_np(pthread_self(), &v.cls, &v.relative) == 0;
    }
    static bool set(QoSValue v) noexcept {
        return pthread_set_qos_class_self_np(v.cls, v.relative) == 0;
    }
};

// Stack-bound to a single reader. A failed restoration is terminal. Never
// continue into a control handler or reuse that thread for a new connection.
template<class API> class ScopedQoS {
    QoSValue prior;
    QoSState current = QoSState::Idle;
    static constexpr QoSValue target{QOS_CLASS_USER_INITIATED, 0};
public:
    ScopedQoS() = default;
    ScopedQoS(const ScopedQoS &) = delete;
    ScopedQoS &operator=(const ScopedQoS &) = delete;
    ~ScopedQoS() { leave(); }

    QoSState enter() noexcept {
        if (current != QoSState::Idle) return current;
        if (!API::read(prior) || prior.relative > 0 || prior.relative < QOS_MIN_RELATIVE_PRIORITY)
            return current = QoSState::Unavailable;
        switch (prior.cls) {
        case QOS_CLASS_USER_INTERACTIVE: return current = QoSState::AlreadyHigh;
        case QOS_CLASS_USER_INITIATED:
            if (!prior.relative) return current = QoSState::AlreadyHigh;
            break;
        case QOS_CLASS_DEFAULT:
        case QOS_CLASS_UTILITY:
        case QOS_CLASS_BACKGROUND: break;
        default: return current = QoSState::Unavailable; // Cannot restore UNSPECIFIED.
        }
        const bool accepted = API::set(target);
        QoSValue observed;
        const bool known = API::read(observed);
        if (accepted && known && observed == target) return current = QoSState::Raised;
        if (!known || observed != prior) {
            current = QoSState::Raised;
            if (!leave()) return current;
        }
        return current = accepted ? QoSState::Unverified : QoSState::Rejected;
    }

    bool leave() noexcept {
        if (current == QoSState::Raised) {
            QoSValue observed;
            current = API::set(prior) && API::read(observed) && observed == prior
                ? QoSState::Idle : QoSState::RestoreFailed;
        }
        return current != QoSState::RestoreFailed;
    }
};
using ReceiverQoS = ScopedQoS<ThreadQoS>;

inline const char *qos_status(QoSState state) noexcept {
    switch (state) {
    case QoSState::Idle: return "Waiting for media";
    case QoSState::Raised: return "User Initiated request confirmed";
    case QoSState::AlreadyHigh: return "Unchanged (already at or above target)";
    case QoSState::Unavailable: return "Baseline unavailable, unchanged";
    case QoSState::Rejected: return "Request rejected, using original QoS";
    case QoSState::Unverified: return "Request unverified, using original QoS";
    case QoSState::RestoreFailed: return "Restore failed, reader retired. Using normal receiver priority";
    }
    return "Unknown";
}
} // namespace fr::rx
