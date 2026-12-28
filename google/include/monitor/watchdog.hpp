#pragma once

#include "monitor/platform/process_watch.hpp"
#include "monitor/platform/shared_memory.hpp"
#include "monitor/shared_state.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace monitor {

inline constexpr std::uint64_t default_watcher_lease_ns = 3'000'000'000ULL;

/// Aggregate progress evidence. A stall classification alone cannot
/// identify a deadlock or determine which operation is running.
enum class health {
    awaiting_heartbeat,
    idle,
    evidence_unavailable,
    healthy,
    /// An overdue channel coexists with current or pending progress.
    degraded,
    gui_stalled,
    globally_stalled_idle,
    globally_stalled_busy,
};

/// Observation of a single channel. Activity and evidence of progress are
/// separate so an idle channel need not be reported as stalled.
struct heartbeat_snapshot {
    channel id { channel::main };
    bool active {};
    std::uint64_t timestamp_ns {};
    std::uint64_t sequence {};
    std::uint64_t expected_since_ns {};
    bool coherent { true };
};

/// An incoherent read is unavailable. An active channel still waiting for
/// its first heartbeat is pending until its deadline passes.
enum class progress_condition {
    inactive,
    pending,
    current,
    overdue,
    unavailable
};

/// Measure elapsed monotonic time from the latest usable heartbeat, or
/// from the later of observation start and activation while still pending.
/// Evidence exactly stale_after_ns old is still within the allowed interval.
[[nodiscard]] progress_condition assess_progress(
    const heartbeat_snapshot& heartbeat, std::uint64_t observation_started_ns,
    std::uint64_t now_ns, std::uint64_t stale_after_ns
) noexcept;

/// Owned observation. Heartbeats carry individual coherence flags because
/// the producer may publish while the watcher reads.
struct watchdog_snapshot {
    std::string process_name;
    lifecycle process_lifecycle { lifecycle::starting };
    std::array<heartbeat_snapshot, heartbeat_channel_count> heartbeats {};
    std::vector<breadcrumb> breadcrumbs;
    std::uint64_t observation_started_ns {};
};

/// A breadcrumb with its producer reservation ticket: the global publication
/// order, gap-free unless a record is lost.
struct sequenced_breadcrumb {
    std::uint64_t ticket {};
    breadcrumb value;
};

/// One incremental collection. Every ticket below next_ticket is resolved
/// exactly once across collections: delivered in items or counted as a loss.
/// before_observation: overwritten before this watcher's first collection.
/// overrun: published after an earlier collection and overwritten before this
/// one (the watcher polled too slowly for the 128-record ring).
/// unpublished: reserved, but still not complete one collection later
/// (a dropped contested publication or a stalled publisher).
/// deferred: a reserved ticket is not yet visible; collection stopped there
/// and retries it once, so later records keep their order.
struct breadcrumb_delta {
    std::vector<sequenced_breadcrumb> items;
    std::uint64_t next_ticket { 1 };
    std::uint64_t before_observation {};
    std::uint64_t overrun {};
    std::uint64_t unpublished {};
    bool deferred {};
};

/// Watcher-side read position in one shared ring. Reads only tickets not yet
/// resolved, so polling does not rebuild the whole ring. No producer change,
/// clock, allocation beyond the returned items, or waiting.
class breadcrumb_cursor final {
public:
    [[nodiscard]] breadcrumb_delta collect(const shared_state& state);
    [[nodiscard]] std::uint64_t next_ticket() const noexcept;

private:
    std::uint64_t next_ { 1 };
    std::uint64_t deferred_ {};
    bool started_ {};
};

/// Owns a process mapping, watcher lease and incremental ring cursor.
/// Moving the session transfers these together.
class watchdog_session final {
public:
    watchdog_session() = default;
    ~watchdog_session();
    watchdog_session(const watchdog_session&) = delete;
    watchdog_session& operator=(const watchdog_session&) = delete;
    watchdog_session(watchdog_session&& other) noexcept;
    watchdog_session& operator=(watchdog_session&& other) noexcept;

    /// Open the mapping and renew the lease only for the requested process
    /// identity. A missing mapping or reused PID yields nullopt.
    [[nodiscard]] static std::optional<watchdog_session>
    attach(platform::process_identity identity);

    [[nodiscard]] bool valid() const noexcept;
    /// Full copy of the current ring, for one-shot readers.
    [[nodiscard]] watchdog_snapshot snapshot() const;
    /// Lifecycle and heartbeats only; pair with collect_breadcrumbs().
    [[nodiscard]] watchdog_snapshot state_snapshot() const;
    /// Records published since the previous call on this session.
    [[nodiscard]] breadcrumb_delta collect_breadcrumbs();
    /// Use monotonic nanoseconds. Resuming an expired lease starts a fresh
    /// observation interval. Deadline arithmetic saturates on overflow.
    void renew_lease(
        std::uint64_t now_ns,
        std::uint64_t duration_ns = default_watcher_lease_ns
    ) noexcept;
    /// Clear the watcher flag, unmap the process and reset the read cursor.
    void release() noexcept;

private:
    [[nodiscard]] watchdog_snapshot read(bool include_ring) const;
    platform::shared_mapping mapping_;
    std::uint64_t observation_started_ns_ {};
    breadcrumb_cursor cursor_;
};

struct memory_trend_summary {
    std::uint64_t duration_ns {};
    std::int64_t rss_delta_bytes {};
    double bytes_per_second {};
    bool sustained_growth {};
};

/// Rolling resident memory samples bounded by capacity and age. Keep
/// the two newest samples even if they span more than the window.
class memory_trend final {
public:
    explicit memory_trend(
        std::size_t capacity = 120,
        std::uint64_t window_ns = 30ULL * 60ULL * 1'000'000'000ULL
    );

    /// Ignore timestamps that do not strictly advance the series.
    void add(std::uint64_t timestamp_ns, std::uint64_t rss_bytes);
    /// Return a zero summary until at least two samples establish an interval.
    [[nodiscard]] memory_trend_summary summary() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;

private:
    struct point {
        std::uint64_t timestamp_ns {};
        std::uint64_t rss_bytes {};
    };

    std::size_t capacity_;
    std::uint64_t window_ns_;
    std::deque<point> points_;
};

/// Use heartbeat evidence to detect stalls. CPU usage distinguishes busy
/// from idle only when all active channels are overdue.
[[nodiscard]] health classify_health(
    const watchdog_snapshot& snapshot, std::uint64_t now_ns,
    std::uint64_t stale_after_ns, double cpu_percent
) noexcept;
[[nodiscard]] const char* health_name(health value) noexcept;
[[nodiscard]] const char* channel_name(channel value) noexcept;
[[nodiscard]] const char* event_name(std::uint16_t value) noexcept;

} // namespace monitor
