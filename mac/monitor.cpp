#include "monitor.hpp"
#include <obs-frontend-api.h>
#include <QtCore/QPointer>
#include <QtCore/QSignalBlocker>
#include <QtCore/QTimer>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QVBoxLayout>
#include <memory>

namespace fr::monitor {
namespace {
constexpr char dock_id[] = "framerelay-monitor";

QString text(const std::string &s) { return QString::fromStdString(s); }

// One line regardless of source names, statistics or error length. Never
// interpret sender-provided strings as markup, even in the tooltip.
class Value final : public QLabel {
    QString full;
    void fit()
    {
        setText(fontMetrics().elidedText(full, Qt::ElideRight, contentsRect().width()));
    }
    void resizeEvent(QResizeEvent *e) override
    {
        QLabel::resizeEvent(e);
        fit();
    }
public:
    explicit Value(QWidget *parent) : QLabel(parent)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    }
    void display(QString value)
    {
        if (value.isEmpty()) value = QStringLiteral("—");
        if (value == full) return;
        full = value.simplified();
        setAccessibleName(full);
        setToolTip("<qt>" + full.toHtmlEscaped() + "</qt>");
        fit();
    }
};

struct Action {
    uint64_t id{}, session{}, token{};
    bool start{};
    bool operator==(const Action &) const = default;
};

class Monitor final : public QWidget {
    QTimer *timer = new QTimer(this);
    QComboBox *selector = new QComboBox(this);
    QPushButton *button = new QPushButton(this);
    Value *trace = new Value(this);
    Value *connection, *capture, *target, *received, *rate, *skipped, *mode,
          *video, *audio, *priority, *buffers, *sender, *receiver, *reconnects, *error;
    uint64_t selected{};
    bool initial = true;
    Action shown{}, pressed{};

    void update_sources()
    {
        if (selector->view()->isVisible()) return; // Don't move the row under the pointer.
        const auto list = sources();
        const QSignalBlocker blocker(selector);
        if (initial && !list.empty()) {
            initial = false;
            if (list.size() == 1) selected = list.front().id;
        }
        int index = -1, row = 0;
        for (const auto &source : list) {
            const auto name = text(source.name);
            if (row == selector->count()) selector->addItem(name);
            if (selector->itemText(row) != name) selector->setItemText(row, name);
            if (selector->itemData(row).toULongLong() != source.id)
                selector->setItemData(row, QVariant::fromValue<qulonglong>(source.id));
            if (source.id == selected) index = row;
            ++row;
        }
        while (selector->count() > row) selector->removeItem(selector->count() - 1);
        if (index < 0) selected = 0;
        selector->setPlaceholderText(list.empty() ? "No FrameRelay sources" : "Select a source");
        selector->setCurrentIndex(index);
        selector->setEnabled(!list.empty());
    }

    void render(const Snapshot &s)
    {
        shown = {s.id, s.session, s.token, !s.recording};
        button->setText(s.recording ? "Stop diagnostics" : "Start diagnostics (5 min)");
        button->setEnabled(s.id && (s.recording || s.can_start));
        trace->display(text(s.trace));
        connection->display(text(s.status));
        capture->display(text(s.capture));
        target->display(text(s.target));
        received->display(text(s.received));
        rate->display(text(s.mbps));
        skipped->display(text(s.skipped));
        mode->display(text(s.mode));
        const bool waiting = s.split && s.queues;
        video->display(waiting ? QString("%1 / %2").arg(s.video).arg(s.video_limit) : QString{});
        audio->display(waiting ? QString("%1 / %2").arg(s.audio_ms, 0, 'f', 1)
                                                   .arg(s.audio_limit_ms) : QString{});
        priority->display(text(s.priority));
        buffers->display(text(s.buffers));
        sender->display(text(s.sender));
        receiver->display(text(s.receiver));
        reconnects->display(text(s.reconnects));
        error->display(text(s.error));
    }

    void refresh() noexcept
    {
        if (!isVisible()) return;
        try {
            update_sources();
            const auto s = selected ? read(selected) : Snapshot{};
            render(s.id == selected ? s : Snapshot{});
        } catch (...) {
            trace->display("Monitor unavailable");
        }
    }

    void showEvent(QShowEvent *e) override
    {
        QWidget::showEvent(e);
        refresh();
        timer->start();
    }
    void hideEvent(QHideEvent *e) override
    {
        timer->stop();
        pressed = {};
        QWidget::hideEvent(e);
    }

public:
    Monitor()
    {
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(10, 8, 10, 8);
        layout->setSpacing(5);
        selector->setAccessibleName("FrameRelay source");
        selector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selector->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        layout->addWidget(selector);
        button->setEnabled(false);
        button->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        layout->addWidget(button);
        trace->setAlignment(Qt::AlignCenter);
        layout->addWidget(trace);

        auto *scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *body = new QWidget(scroll);
        auto *grid = new QGridLayout(body);
        grid->setContentsMargins(0, 0, 3, 0);
        grid->setHorizontalSpacing(8);
        grid->setVerticalSpacing(3);
        grid->setColumnStretch(1, 1);
        int row = 0;
        auto section = [&](const char *title) {
            auto *label = new QLabel(title, body);
            auto font = label->font();
            font.setBold(true);
            label->setFont(font);
            label->setContentsMargins(0, row ? 9 : 3, 0, 1);
            grid->addWidget(label, row++, 0, 1, 2);
        };
        auto field = [&](const char *name) {
            auto *value = new Value(body);
            grid->addWidget(new QLabel(name, body), row, 0);
            grid->addWidget(value, row++, 1);
            return value;
        };
        section("Stream");
        connection = field("Connection");
        capture = field("Capture");
        received = field("Received FPS");
        target = field("Target FPS");
        rate = field("Media Mbps");
        skipped = field("Skipped ticks");
        section("Receiver");
        mode = field("Mode");
        priority = field("Reader QoS");
        buffers = field("Large buffers");
        section("Split queue · waiting / limit");
        video = field("Video frames");
        audio = field("Audio ms");
        section("Session");
        sender = field("Windows");
        receiver = field("macOS");
        reconnects = field("Reconnects");
        error = field("Last error");
        grid->setRowStretch(row, 1);
        scroll->setWidget(body);
        layout->addWidget(scroll, 1);
        setMinimumWidth(220);
        timer->setInterval(1000);
        connect(timer, &QTimer::timeout, this, &Monitor::refresh);
        connect(selector, &QComboBox::currentIndexChanged, this, [this](int index) {
            selected = selector->itemData(index).toULongLong();
            pressed = {};
            refresh();
        });
        // A refresh may land between mouse-down and mouse-up. Revalidate
        // the displayed action here and the live instance in the receiver.
        connect(button, &QPushButton::pressed, this, [this] { pressed = shown; });
        connect(button, &QPushButton::clicked, this, [this] {
            const auto action = pressed;
            pressed = {};
            if (isVisible() && action.id && action == shown && action.id == selected) {
                try {
                    diagnostic(action.id, action.session, action.token, action.start);
                } catch (...) {
                    // Never unwind through the host event loop.
                }
            }
            refresh();
        });
    }
    QSize sizeHint() const override { return {300, 520}; }
};

QPointer<Monitor> dock;
} // namespace

void install() noexcept
{
    if (dock) return;
    try {
        auto widget = std::make_unique<Monitor>();
        if (obs_frontend_add_dock_by_id(dock_id, "FrameRelay Monitor", widget.get()))
            dock = widget.release();
    } catch (...) {
        // An optional monitor must not prevent the source from loading.
    }
}

void shutdown() noexcept
{
    if (!dock) return;
    obs_frontend_remove_dock(dock_id);
    // OBS may defer destruction of the container. Destroy our child before
    // unloading its vtable, unless the parent already deleted it synchronously.
    delete dock.data();
}
} // namespace fr::monitor
