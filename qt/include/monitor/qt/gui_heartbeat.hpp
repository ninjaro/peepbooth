#pragma once

#include "monitor/client.hpp"

#include <QObject>
#include <QTimer>

namespace monitor::qt {

/// Uses the GUI event loop to report progress. A blocked event loop must
/// not be masked by a timer on a background worker.
class gui_heartbeat final : public QObject {
public:
    explicit gui_heartbeat(QObject* parent = nullptr, int interval_ms = 500);
    ~gui_heartbeat() override;

    gui_heartbeat(const gui_heartbeat&) = delete;
    gui_heartbeat& operator=(const gui_heartbeat&) = delete;

private:
    client::progress_owner progress_;
    QTimer timer_;
};

} // namespace monitor::qt
