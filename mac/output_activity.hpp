#pragma once

namespace fr::upgrade {

// AC-059. Frontend notifications are serialized on the OBS UI thread.
class OutputActivity {
public:
    enum class Output : unsigned { recording = 1, streaming = 2, replay = 4, camera = 8 };

    void loaded() noexcept { loaded_ = true; }
    void busy(Output output) noexcept { outputs_ |= static_cast<unsigned>(output); }
    void stopped(Output output) noexcept { outputs_ &= ~static_cast<unsigned>(output); }
    void exiting() noexcept { exiting_ = true; }

    bool idle(bool frontend_active) const noexcept
    {
        return loaded_ && !exiting_ && outputs_ == 0 && !frontend_active;
    }

private:
    unsigned outputs_{};
    bool loaded_{}, exiting_{};
};

} // namespace fr::upgrade
