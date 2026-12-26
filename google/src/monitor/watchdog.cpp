#include "monitor/watchdog.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace monitor {
namespace {

    heartbeat_snapshot
    read_heartbeat(const heartbeat_slot& slot, const channel id) noexcept {
        heartbeat_snapshot result;
        result.id = id;
        result.coherent = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto before = slot.revision.load(std::memory_order_seq_cst);
            if ((before & 1U) != 0)
                continue;
            result.active = slot.active.load(std::memory_order_relaxed) != 0;
            result.timestamp_ns
                = slot.timestamp_ns.load(std::memory_order_relaxed);
            result.sequence = slot.sequence.load(std::memory_order_relaxed);
            result.expected_since_ns
                = slot.expected_since_ns.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (before == slot.revision.load(std::memory_order_seq_cst)) {
                result.coherent = true;
                break;
            }
        }
        return result;
    }

    std::optional<breadcrumb> read_breadcrumb(
        const breadcrumb_slot& slot, const std::uint64_t ticket
    ) noexcept {
        const std::uint64_t expected = ticket << 1U;
        const auto before = slot.commit.load(std::memory_order_seq_cst);
        if (before != expected
            || slot.ticket.load(std::memory_order_relaxed) != ticket) {
            return std::nullopt;
        }
        const auto packed
            = slot.event_and_flags.load(std::memory_order_relaxed);
        breadcrumb result {
            .timestamp_ns = slot.timestamp_ns.load(std::memory_order_relaxed),
            .event_id = static_cast<std::uint16_t>(packed & 0xffffU),
            .flags = static_cast<std::uint16_t>(packed >> 16U),
            .source_id = slot.source_id.load(std::memory_order_relaxed),
            .arg0 = slot.arg0.load(std::memory_order_relaxed),
            .arg1 = slot.arg1.load(std::memory_order_relaxed),
        };
        std::atomic_thread_fence(std::memory_order_acquire);
        return slot.commit.load(std::memory_order_seq_cst) == expected
            ? std::optional(result)
            : std::nullopt;
    }

} // namespace

watchdog_session::~watchdog_session() { release(); }

watchdog_session::watchdog_session(watchdog_session&& other) noexcept
    : mapping_(std::move(other.mapping_))
    , observation_started_ns_(std::exchange(other.observation_started_ns_, 0))
    , cursor_(std::exchange(other.cursor_, {})) { }

watchdog_session&
watchdog_session::operator=(watchdog_session&& other) noexcept {
    if (this != &other) {
        release();
        mapping_ = std::move(other.mapping_);
        observation_started_ns_
            = std::exchange(other.observation_started_ns_, 0);
        cursor_ = std::exchange(other.cursor_, {});
    }
    return *this;
}

std::optional<watchdog_session>
watchdog_session::attach(const platform::process_identity identity) {
    auto mapping = platform::open_process_mapping(identity.pid);
    if (!mapping || !platform::matches_process(*mapping->get(), identity)) {
        return std::nullopt;
    }
    watchdog_session result;
    result.mapping_ = std::move(*mapping);
    result.renew_lease(platform::monotonic_time_ns());
    return result;
}

bool watchdog_session::valid() const noexcept {
    return static_cast<bool>(mapping_);
}

watchdog_snapshot watchdog_session::snapshot() const { return read(true); }

watchdog_snapshot watchdog_session::state_snapshot() const {
    return read(false);
}

breadcrumb_delta watchdog_session::collect_breadcrumbs() {
    const shared_state* state = mapping_.get();
    if (state == nullptr)
        return {};
    return cursor_.collect(*state);
}

watchdog_snapshot watchdog_session::read(const bool include_ring) const {
    watchdog_snapshot result;
    const shared_state* state = mapping_.get();
    if (state == nullptr) {
        return result;
    }
    result.observation_started_ns = observation_started_ns_;
    const auto name_end = std::find(
        state->process_name.begin(), state->process_name.end(), '\0'
    );
    result.process_name.assign(state->process_name.begin(), name_end);
    result.process_lifecycle = static_cast<lifecycle>(
        state->process_lifecycle.load(std::memory_order_acquire)
    );
    for (std::size_t index = 0; index < result.heartbeats.size(); ++index) {
        result.heartbeats[index] = read_heartbeat(
            state->heartbeats[index],
            static_cast<channel>(static_cast<std::uint8_t>(index + 1U))
        );
    }

    if (!include_ring)
        return result;
    const auto newest
        = state->breadcrumb_ticket.load(std::memory_order_acquire);
    const auto oldest = newest > breadcrumb_capacity
        ? newest - breadcrumb_capacity + 1U
        : std::uint64_t { 1 };
    result.breadcrumbs.reserve(
        static_cast<std::size_t>(newest >= oldest ? newest - oldest + 1U : 0)
    );
    for (std::uint64_t ticket = oldest; ticket <= newest && ticket != 0;
         ++ticket) {
        const auto& slot
            = state->breadcrumbs[(ticket - 1U) % breadcrumb_capacity];
        if (auto item = read_breadcrumb(slot, ticket)) {
            result.breadcrumbs.push_back(*item);
        }
    }
    return result;
}

void watchdog_session::renew_lease(
    const std::uint64_t now_ns, const std::uint64_t duration_ns
) noexcept {
    shared_state* state = mapping_.get();
    if (state == nullptr) {
        return;
    }
    const auto process_lifecycle = static_cast<lifecycle>(
        state->process_lifecycle.load(std::memory_order_acquire)
    );
    if (process_lifecycle == lifecycle::stopping
        || process_lifecycle == lifecycle::clean_exit) {
        state->watcher_present.store(0, std::memory_order_release);
        state->watcher_lease_until_ns.store(0, std::memory_order_release);
        return;
    }
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    if (state->watcher_present.load(std::memory_order_acquire) == 0
        || state->watcher_lease_until_ns.load(std::memory_order_acquire)
            < now_ns)
        observation_started_ns_ = now_ns;
    state->watcher_lease_until_ns.store(
        duration_ns > maximum - now_ns ? maximum : now_ns + duration_ns,
        std::memory_order_release
    );
    state->watcher_present.store(1, std::memory_order_release);
}

void watchdog_session::release() noexcept {
    if (shared_state* state = mapping_.get()) {
        state->watcher_present.store(0, std::memory_order_release);
        state->watcher_lease_until_ns.store(0, std::memory_order_release);
    }
    mapping_ = {};
    observation_started_ns_ = 0;
    cursor_ = {};
}

breadcrumb_delta breadcrumb_cursor::collect(const shared_state& state) {
    breadcrumb_delta result;
    const auto newest = state.breadcrumb_ticket.load(std::memory_order_acquire);
    // The reservation counter only grows within one mapping. A smaller value
    // cannot be ordered against what was already delivered; restart there.
    if (newest + 1U < next_) {
        next_ = newest + 1U;
        deferred_ = 0;
    }
    const auto oldest = newest > breadcrumb_capacity
        ? newest - breadcrumb_capacity + 1U
        : std::uint64_t { 1 };
    if (next_ < oldest) {
        (started_ ? result.overrun : result.before_observation)
            += oldest - next_;
        next_ = oldest;
    }
    started_ = true;
    for (; next_ <= newest; ++next_) {
        const auto& slot
            = state.breadcrumbs[(next_ - 1U) % breadcrumb_capacity];
        if (auto item = read_breadcrumb(slot, next_)) {
            result.items.push_back({ next_, *item });
            continue;
        }
        // A newer ticket owns the slot (complete or in progress): this record
        // was overwritten before the watcher read it.
        if ((slot.commit.load(std::memory_order_seq_cst) >> 1U) > next_) {
            ++result.overrun;
            continue;
        }
        // Reserved but not visible. Wait one collection so a publisher that
        // is still writing keeps its place; a contested publication that was
        // dropped never appears and is then counted.
        if (deferred_ == next_) {
            ++result.unpublished;
            deferred_ = 0;
            continue;
        }
        deferred_ = next_;
        result.deferred = true;
        break;
    }
    result.next_ticket = next_;
    return result;
}

std::uint64_t breadcrumb_cursor::next_ticket() const noexcept { return next_; }

memory_trend::memory_trend(
    const std::size_t capacity, const std::uint64_t window_ns
)
    : capacity_(std::max<std::size_t>(capacity, 2))
    , window_ns_(window_ns) { }

void memory_trend::add(
    const std::uint64_t timestamp_ns, const std::uint64_t rss_bytes
) {
    if (!points_.empty() && timestamp_ns <= points_.back().timestamp_ns) {
        return;
    }
    points_.push_back({ timestamp_ns, rss_bytes });
    while (points_.size() > capacity_
           || (points_.size() > 2
               && timestamp_ns - points_.front().timestamp_ns > window_ns_)) {
        points_.pop_front();
    }
}

memory_trend_summary memory_trend::summary() const noexcept {
    memory_trend_summary result;
    if (points_.size() < 2) {
        return result;
    }
    result.duration_ns
        = points_.back().timestamp_ns - points_.front().timestamp_ns;
    result.rss_delta_bytes
        = points_.back().rss_bytes >= points_.front().rss_bytes
        ? static_cast<std::int64_t>(
              points_.back().rss_bytes - points_.front().rss_bytes
          )
        : -static_cast<std::int64_t>(
              points_.front().rss_bytes - points_.back().rss_bytes
          );
    if (result.duration_ns == 0) {
        return result;
    }

    // Least-squares slope describes the complete window rather than a single
    // high-water threshold.  Requiring mostly nondecreasing samples, repeated
    // positive steps in both halves of a minimum observation period, avoids
    // treating startup allocations followed by a plateau as sustained growth.
    const auto origin = static_cast<double>(points_.front().timestamp_ns);
    double sum_x = 0;
    double sum_y = 0;
    for (const auto& sample_point : points_) {
        sum_x
            += (static_cast<double>(sample_point.timestamp_ns) - origin) / 1e9;
        sum_y += static_cast<double>(sample_point.rss_bytes);
    }
    const auto count = static_cast<double>(points_.size());
    const double mean_x = sum_x / count;
    const double mean_y = sum_y / count;
    double numerator = 0;
    double denominator = 0;
    std::size_t nondecreasing = 0;
    std::size_t increasing = 0;
    for (std::size_t index = 0; index < points_.size(); ++index) {
        const double x
            = (static_cast<double>(points_[index].timestamp_ns) - origin) / 1e9;
        const auto y = static_cast<double>(points_[index].rss_bytes);
        numerator += (x - mean_x) * (y - mean_y);
        denominator += (x - mean_x) * (x - mean_x);
        if (index != 0
            && points_[index].rss_bytes >= points_[index - 1].rss_bytes) {
            ++nondecreasing;
        }
        if (index != 0
            && points_[index].rss_bytes > points_[index - 1].rss_bytes) {
            ++increasing;
        }
    }
    const std::size_t intervals = points_.size() - 1;
    const std::size_t midpoint = points_.size() / 2;
    constexpr std::uint64_t minimum_observation_ns = 5'000'000'000ULL;
    const std::uint64_t required_observation_ns
        = std::min(window_ns_, minimum_observation_ns);
    result.bytes_per_second = denominator > 0 ? numerator / denominator : 0;
    result.sustained_growth = points_.size() >= 4
        && result.duration_ns >= required_observation_ns
        && result.rss_delta_bytes > 0 && result.bytes_per_second > 0
        && nondecreasing * 3 >= intervals * 2 && increasing >= 2
        && increasing * 5 >= intervals
        && points_[midpoint].rss_bytes > points_.front().rss_bytes
        && points_.back().rss_bytes > points_[midpoint].rss_bytes;
    return result;
}

std::size_t memory_trend::size() const noexcept { return points_.size(); }

progress_condition assess_progress(
    const heartbeat_snapshot& heartbeat,
    const std::uint64_t observation_started_ns, const std::uint64_t now_ns,
    const std::uint64_t stale_after_ns
) noexcept {
    if (!heartbeat.coherent)
        return progress_condition::unavailable;
    if (!heartbeat.active)
        return progress_condition::inactive;
    const auto baseline
        = std::max(heartbeat.expected_since_ns, observation_started_ns);
    const bool pending
        = heartbeat.timestamp_ns == 0 || heartbeat.timestamp_ns < baseline;
    const auto evidence = pending ? baseline : heartbeat.timestamp_ns;
    if (now_ns >= evidence && now_ns - evidence > stale_after_ns)
        return progress_condition::overdue;
    return pending ? progress_condition::pending : progress_condition::current;
}

health classify_health(
    const watchdog_snapshot& snapshot, const std::uint64_t now_ns,
    const std::uint64_t stale_after_ns, const double cpu_percent
) noexcept {
    if (snapshot.process_lifecycle == lifecycle::stopping
        || snapshot.process_lifecycle == lifecycle::clean_exit)
        return health::idle;
    bool any_active = false;
    bool any_current = false;
    bool any_stale = false;
    bool gui_active = false;
    bool gui_stale = false;
    bool non_gui_current = false;
    bool any_pending = false;
    for (const auto& heartbeat : snapshot.heartbeats) {
        const auto condition = assess_progress(
            heartbeat, snapshot.observation_started_ns, now_ns, stale_after_ns
        );
        if (condition == progress_condition::unavailable)
            return health::evidence_unavailable;
        if (condition == progress_condition::inactive) {
            continue;
        }
        any_active = true;
        const bool stale = condition == progress_condition::overdue;
        const bool current = condition == progress_condition::current;
        any_pending = any_pending || condition == progress_condition::pending;
        any_current = any_current || current;
        any_stale = any_stale || stale;
        if (heartbeat.id == channel::gui) {
            gui_active = true;
            gui_stale = stale;
        } else {
            non_gui_current = non_gui_current || current;
        }
    }
    if (!any_active) {
        return snapshot.process_lifecycle == lifecycle::running
            ? health::idle
            : health::awaiting_heartbeat;
    }
    if (gui_active && gui_stale && non_gui_current) {
        return health::gui_stalled;
    }
    if (!any_current && !any_pending) {
        return cpu_percent >= 20.0 ? health::globally_stalled_busy
                                   : health::globally_stalled_idle;
    }
    if (any_stale)
        return health::degraded;
    return any_pending ? health::awaiting_heartbeat : health::healthy;
}

const char* health_name(const health value) noexcept {
    switch (value) {
    case health::awaiting_heartbeat:
        return "AWAITING_HEARTBEAT";
    case health::idle:
        return "IDLE";
    case health::evidence_unavailable:
        return "EVIDENCE_UNAVAILABLE";
    case health::healthy:
        return "HEALTHY";
    case health::degraded:
        return "DEGRADED";
    case health::gui_stalled:
        return "GUI_STALLED";
    case health::globally_stalled_idle:
        return "STALLED_IDLE";
    case health::globally_stalled_busy:
        return "STALLED_BUSY";
    }
    return "UNKNOWN";
}

const char* channel_name(const channel value) noexcept {
    switch (value) {
    case channel::main:
        return "main";
    case channel::gui:
        return "gui";
    case channel::core:
        return "core";
    case channel::worker:
        return "worker";
    }
    return "unknown";
}

const char* event_name(const std::uint16_t value) noexcept {
    switch (static_cast<event>(value)) {
    case event::configuration_loaded:
        return "configuration.loaded";
    case event::output_ready:
        return "output.ready";
    case event::stream_started:
        return "stream.started";
    case event::stream_stopped:
        return "stream.stopped";
    }
    return "unknown";
}

} // namespace monitor
