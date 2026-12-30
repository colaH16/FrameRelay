// AC-094/095. Link mac/monitor.cpp and Qt Widgets, without a live OBS frontend.
// From the repo root, set OBS_SRC, OBS_INCLUDE (generated obsconfig.h),
// SIMDE and QT (SDK root), then run:
// xcrun clang++ -std=c++20 -Wall -Wextra -Werror -isystem "$OBS_SRC/libobs" -isystem "$OBS_SRC/frontend/api" -isystem "$SIMDE" -I "$OBS_INCLUDE" -iframework "$QT/lib" -F "$QT/lib" -framework QtWidgets -framework QtGui -framework QtCore -Wl,-rpath,"$QT/lib" tests/monitor.cpp mac/monitor.cpp -o "$TMPDIR/test-monitor"
// QT_PLUGIN_PATH="$QT/plugins" "$TMPDIR/test-monitor"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../mac/monitor.hpp"
#include <obs-frontend-api.h>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QScrollBar>
#include <cassert>

namespace {
using namespace fr::monitor;
QPointer<QWidget> widget;
bool accept = false, synchronous = true;
int added{}, removed{}, requests{}, reads{};
std::vector<Source> list;
Snapshot live;

bool displays(const QString &value)
{
    for (auto *label : widget->findChildren<QLabel *>())
        if (label->accessibleName() == value) return true;
    return false;
}
} // namespace

extern "C" bool obs_frontend_add_dock_by_id(const char *, const char *, void *w)
{
    ++added;
    widget = static_cast<QWidget *>(w);
    return accept;
}

extern "C" void obs_frontend_remove_dock(const char *)
{
    ++removed;
    if (synchronous) delete widget.data();
}

namespace fr::monitor {
std::vector<Source> sources() { return list; }
Snapshot read(uint64_t id)
{
    ++reads;
    return id == live.id ? live : Snapshot{};
}
bool diagnostic(uint64_t id, uint64_t session, uint64_t token, bool start)
{
    ++requests;
    if (id != live.id || session != live.session || token != live.token ||
        (start ? !live.can_start : !live.recording)) return false;
    live.can_start = false;
    live.recording = start;
    live.token = start ? 3 : 0;
    live.trace = start ? "Recording · Rows 0 · Lost 0" : "Saving · Rows 1 · Lost 0";
    return true;
}
} // namespace fr::monitor

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    install();
    assert(!widget && added == 1);
    accept = true;
    install();
    install();
    assert(widget && added == 2);
    auto *timer = widget->findChild<QTimer *>(QString{}, Qt::FindDirectChildrenOnly);
    auto *button = widget->findChild<QPushButton *>();
    auto *combo = widget->findChild<QComboBox *>();
    auto *scroll = widget->findChild<QScrollArea *>()->verticalScrollBar();
    auto tick = [&] {
        const bool invoked = QMetaObject::invokeMethod(timer, "timeout");
        assert(invoked);
        app.processEvents();
    };
    assert(!timer->isActive() && !reads);
    widget->resize(260, 260);
    widget->show();
    tick();
    assert(timer->isActive() && timer->interval() == 1000 && !button->isEnabled());
    list = {{1, "Source"}};
    live.id = 1;
    live.session = 7;
    live.can_start = true;
    live.queues = live.split = true;
    live.video_limit = 36;
    live.audio_limit_ms = 700;
    live.error = "<b>literal text</b>";
    tick();
    assert(combo->currentIndex() == 0 && button->isEnabled());
    assert(displays("0 / 36") && displays("0.0 / 700") && displays("<b>literal text</b>"));
    const auto geometry = button->geometry();
    scroll->setValue(30);
    assert(scroll->value() == 30);
    live.queues = live.split = false;
    live.error.assign(500, 'x');
    live.received = "0.0";
    tick();
    assert(!displays("0 / 36") && !displays("0.0 / 700") && displays("0.0"));
    assert(scroll->value() == 30 && geometry == button->geometry());

    // Stale start after reconnect must retain the previously displayed session.
    ++live.session;
    button->click();
    assert(requests == 1 && !live.recording);
    button->click();
    assert(requests == 2 && live.recording && displays("Recording · Rows 0 · Lost 0"));
    widget->hide();
    const int before = reads;
    tick();
    assert(!timer->isActive() && reads == before && live.recording);
    widget->show();
    ++live.token; // A different trace started between refreshes.
    button->click();
    assert(requests == 3 && live.recording);
    button->click();
    assert(requests == 4 && !live.recording && !button->isEnabled());
    assert(displays("Saving · Rows 1 · Lost 0"));
    live.trace = "Saved · Rows 1 · Lost 0";
    live.can_start = true;
    tick();
    assert(displays("Saved · Rows 1 · Lost 0") && button->isEnabled());
    live.trace = "Failed to save · Rows 1 · Lost 2";
    list.insert(list.begin(), {2, "Second"});
    tick();
    assert(displays("Failed to save · Rows 1 · Lost 2") && combo->currentIndex() == 1);
    // Replacement under the same name cannot inherit selection or an old click.
    list = {{3, "Source"}};
    live.id = 3;
    button->click();
    assert(requests == 5 && !live.recording && combo->currentIndex() == -1);
    tick();
    assert(combo->currentIndex() == -1 && !button->isEnabled());
    combo->setCurrentIndex(0);
    assert(button->isEnabled());
    button->click();
    assert(requests == 6 && live.recording);
    // An intervening refresh must not change the target of a held button.
    button->pressed();
    ++live.token;
    tick();
    button->clicked();
    assert(requests == 6 && live.recording);
    shutdown();
    shutdown();
    assert(!widget && removed == 1 && live.recording);
    synchronous = false;
    list.push_back({4, "Other"});
    install();
    widget->show();
    assert(widget->findChild<QComboBox *>()->currentIndex() == -1);
    shutdown();
    assert(!widget && removed == 2);
    install();
    delete widget.data();
    shutdown();
    assert(!widget && removed == 2);
}
