#include "../../../src/monitor/breadcrumb_ring.hpp"
#include "monitor/client.hpp"
#include "monitor/console_watch.hpp"
#include "monitor/observed_process.hpp"
#include "monitor/platform/process_watch.hpp"
#include "monitor/platform/shared_memory.hpp"
#include "monitor/watchdog.hpp"
#include "watchdog_checks.hpp"

#include <array>
#include <barrier>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#if defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace monitor_test {

void test_breadcrumb_wrap_order() {
#if defined(__linux__) && !defined(__ANDROID__)
    if constexpr (!monitor::instrumentation_enabled)
        return;
    monitor::client producer;
    check(producer.start("ring-order"), "start ring order producer");
    const auto identity = monitor::platform::read_process_identity(
        monitor::platform::current_process_id()
    );
    if (!identity) {
        check(false, "ring order process identity");
        return;
    }
    auto raw = monitor::platform::open_process_mapping(identity->pid);
    auto watcher = monitor::watchdog_session::attach(*identity);
    if (!raw || !watcher) {
        check(false, "ring order mapping and watcher");
        return;
    }
    auto& state = *raw->get();
    const monitor::breadcrumb current {
        .timestamp_ns = 200,
        .event_id = 23,
        .flags = 17,
        .source_id = 2,
        .arg0 = 42,
        .arg1 = 43,
    };
    const monitor::breadcrumb delayed {
        .timestamp_ns = 100,
        .event_id = 22,
        .flags = 16,
        .source_id = 1,
        .arg0 = 1,
        .arg1 = 2,
    };
    check(
        !monitor::detail::publish_breadcrumb(state, 0, current),
        "zero is not a publication ticket"
    );
    check(
        !monitor::detail::publish_breadcrumb(
            state, (std::numeric_limits<std::uint64_t>::max() >> 1U) + 1U,
            current
        ),
        "ticket exhaustion cannot wrap the commit encoding"
    );
    constexpr std::uint64_t wrapped = 1 + monitor::breadcrumb_capacity;
    state.breadcrumb_ticket.store(wrapped);
    check(
        monitor::detail::publish_breadcrumb(state, wrapped, current),
        "new ticket publishes after wrapping an unclaimed reservation"
    );
    check(
        !monitor::detail::publish_breadcrumb(state, 1, delayed),
        "delayed reservation cannot replace a newer committed ticket"
    );
    const auto snapshot = watcher->snapshot();
    check(
        snapshot.breadcrumbs.size() == 1
            && snapshot.breadcrumbs.front().arg0 == current.arg0
            && snapshot.breadcrumbs.front().arg1 == current.arg1,
        "real observer retains the newer complete payload"
    );
    auto& slot = state.breadcrumbs[0];
    // The first publisher is now suspended after claiming, before payload
    // completion. A wrapped writer must not touch any of its fields.
    slot.commit.store(3);
    slot.ticket.store(1);
    slot.arg0.store(delayed.arg0);
    slot.arg1.store(delayed.arg1);
    check(
        !monitor::detail::publish_breadcrumb(state, wrapped, current),
        "busy slot drops a wrapped publication without waiting"
    );
    check(
        slot.commit.load() == 3 && slot.ticket.load() == 1
            && slot.arg0.load() == delayed.arg0
            && slot.arg1.load() == delayed.arg1,
        "wrapped publisher leaves the in-flight owner's payload untouched"
    );
    check(
        watcher->snapshot().breadcrumbs.empty(),
        "observer omits an in-progress or overwritten record"
    );
    slot.commit.store(2); // original owner completes; its ticket has expired
    state.breadcrumb_ticket.store(wrapped + monitor::breadcrumb_capacity);
    check(
        monitor::detail::publish_breadcrumb(
            state, wrapped + monitor::breadcrumb_capacity, current
        ),
        "slot accepts later work after its owner completes"
    );
    check(
        watcher->snapshot().breadcrumbs.size() == 1,
        "observer recovers after a dropped wrap without reset or retry"
    );
#endif
}

void test_concurrent_breadcrumb_snapshots() {
#if defined(__linux__) && !defined(__ANDROID__)
    if constexpr (!monitor::instrumentation_enabled)
        return;
    monitor::client producer;
    check(producer.start("ring-writers"), "start concurrent ring producer");
    const auto identity = monitor::platform::read_process_identity(
        monitor::platform::current_process_id()
    );
    if (!identity) {
        check(false, "concurrent ring process identity");
        return;
    }
    auto watcher = monitor::watchdog_session::attach(*identity);
    if (!watcher) {
        check(false, "attach concurrent ring watcher");
        return;
    }
    watcher->renew_lease(
        monitor::platform::monotonic_time_ns(), 60'000'000'000ULL
    );
    std::barrier start(5);
    std::atomic<unsigned> completed { 0 };
    std::array<std::jthread, 4> workers;
    for (std::size_t index = 0; index < workers.size(); ++index) {
        workers[index] = std::jthread([&, index] {
            const auto source = static_cast<std::uint32_t>(index + 1);
            start.arrive_and_wait();
            for (std::uint64_t iteration = 0; iteration < 4096; ++iteration) {
                const auto value
                    = (static_cast<std::uint64_t>(source) << 32U) | iteration;
                producer.breadcrumb(
                    monitor::event::stream_stopped, source, value, ~value, 17
                );
            }
            completed.fetch_add(1);
        });
    }
    bool coherent = true;
    std::size_t records = 0;
    const auto inspect = [&] {
        const auto snapshot = watcher->snapshot();
        coherent = coherent
            && snapshot.breadcrumbs.size() <= monitor::breadcrumb_capacity;
        for (const auto& record : snapshot.breadcrumbs) {
            ++records;
            coherent = coherent && record.arg1 == ~record.arg0
                && record.source_id
                    == static_cast<std::uint32_t>(record.arg0 >> 32U)
                && record.event_id
                    == static_cast<std::uint16_t>(
                        monitor::event::stream_stopped
                    )
                && record.flags == 17;
        }
    };
    start.arrive_and_wait();
    while (completed.load() < workers.size())
        inspect();
    for (auto& worker : workers)
        worker.join();
    inspect();
    check(records > 0, "concurrent observer receives real publications");
    check(coherent, "wrapped concurrent records never mix publisher payloads");
#endif
}

namespace {
    monitor::breadcrumb crumb(const std::uint64_t value) {
        return { .timestamp_ns = 1000 + value,
                 .event_id
                 = static_cast<std::uint16_t>(monitor::event::stream_started),
                 .flags = 0,
                 .source_id = 7,
                 .arg0 = value,
                 .arg1 = ~value };
    }

    // The producer's two steps, separately: reserve a ticket, then publish.
    std::uint64_t reserve(monitor::shared_state& state) {
        return state.breadcrumb_ticket.fetch_add(1) + 1;
    }

    std::uint64_t publish(monitor::shared_state& state) {
        const auto ticket = reserve(state);
        monitor::detail::publish_breadcrumb(state, ticket, crumb(ticket));
        return ticket;
    }

    bool ordered(
        const monitor::breadcrumb_delta& delta, const std::uint64_t first,
        const std::uint64_t last
    ) {
        if (delta.items.size() != last - first + 1)
            return false;
        for (std::size_t index = 0; index < delta.items.size(); ++index) {
            const auto& item = delta.items[index];
            if (item.ticket != first + index || item.value.arg0 != item.ticket
                || item.value.arg1 != ~item.ticket)
                return false;
        }
        return true;
    }
}

// Platform-independent: an in-process ring exercises the watcher cursor
// without shared memory, timing or threads.
void test_breadcrumb_cursor() {
    auto owned = std::make_unique<monitor::shared_state>();
    auto& state = *owned;
    monitor::breadcrumb_cursor cursor;
    auto delta = cursor.collect(state);
    check(
        delta.items.empty() && delta.next_ticket == 1 && !delta.deferred
            && delta.before_observation == 0,
        "empty ring yields nothing"
    );
    for (int index = 0; index < 3; ++index)
        static_cast<void>(publish(state));
    delta = cursor.collect(state);
    check(
        ordered(delta, 1, 3) && delta.next_ticket == 4, "new records in order"
    );
    check(
        cursor.collect(state).items.empty(), "collected records are not reread"
    );

    for (int index = 0; index < 200; ++index)
        static_cast<void>(publish(state));
    delta = cursor.collect(state);
    check(
        delta.overrun == 72 && ordered(delta, 76, 203)
            && delta.before_observation == 0 && delta.next_ticket == 204,
        "records overwritten between polls are counted, the rest delivered"
    );
    monitor::breadcrumb_cursor late;
    delta = late.collect(state);
    check(
        delta.before_observation == 75 && delta.overrun == 0
            && ordered(delta, 76, 203),
        "a new watcher counts what predates it separately from overrun"
    );

    const auto pending = reserve(state);
    const auto after = publish(state);
    delta = cursor.collect(state);
    check(
        delta.deferred && delta.items.empty() && delta.next_ticket == pending,
        "an unfinished reservation holds later records back once"
    );
    monitor::detail::publish_breadcrumb(state, pending, crumb(pending));
    delta = cursor.collect(state);
    check(
        ordered(delta, pending, after) && delta.unpublished == 0,
        "a publisher finishing within one poll keeps its place"
    );

    const auto dropped = reserve(state);
    const auto next = publish(state);
    check(cursor.collect(state).deferred, "first miss is deferred");
    delta = cursor.collect(state);
    check(
        delta.unpublished == 1 && ordered(delta, next, next) && !delta.deferred
            && delta.next_ticket == next + 1,
        "a reservation still missing one poll later is counted, not awaited"
    );
    static_cast<void>(dropped);

    // The slot already belongs to a newer ticket: overwritten, not pending.
    const auto overwritten = reserve(state);
    state.breadcrumbs[(overwritten - 1) % monitor::breadcrumb_capacity]
        .commit.store((overwritten + monitor::breadcrumb_capacity) << 1U);
    delta = cursor.collect(state);
    check(
        delta.overrun == 1 && delta.items.empty() && !delta.deferred
            && delta.next_ticket == overwritten + 1,
        "a slot owned by a newer ticket is an overrun"
    );

    auto restarted = std::make_unique<monitor::shared_state>();
    static_cast<void>(publish(*restarted));
    delta = cursor.collect(*restarted);
    check(
        delta.items.empty() && delta.next_ticket == 2,
        "a smaller reservation counter restarts after its newest ticket"
    );
    static_cast<void>(publish(*restarted));
    check(ordered(cursor.collect(*restarted), 2, 2), "restart then continues");
}

void test_breadcrumb_history() {
    const monitor::platform::process_identity identity { 42, 99 };
    monitor::observation_history history(identity, 3);
    monitor::process_observation observation;
    observation.identity = identity;
    observation.observed_at_ns = 10;
    observation.status = monitor::observation_status::sample_unavailable;
    observation.stale_after_ns = 1'000;
    for (std::uint64_t ticket = 1; ticket <= 5; ++ticket)
        observation.breadcrumbs.items.push_back({ ticket, crumb(ticket) });
    observation.breadcrumbs.next_ticket = 6;
    observation.breadcrumbs.before_observation = 2;
    check(history.add(observation), "retain observation with breadcrumbs");
    const auto& window = history.records().back().breadcrumbs;
    check(
        window && window->collected == 5 && window->next_ticket == 6
            && window->before_observation == 2,
        "record keeps the resolved ticket window, not the payloads"
    );
    check(
        history.breadcrumbs().size() == 3
            && history.breadcrumbs().front().ticket == 3
            && history.breadcrumbs_overwritten() == 2,
        "breadcrumb history is bounded and keeps the newest"
    );
    observation.observed_at_ns = 11;
    observation.breadcrumbs.items = { { 5, crumb(5) }, { 6, crumb(6) } };
    observation.breadcrumbs.next_ticket = 7;
    observation.breadcrumbs.before_observation = 0;
    observation.breadcrumbs.overrun = 4;
    check(history.add(observation), "second poll");
    const auto& totals = history.breadcrumb_totals();
    check(
        history.breadcrumbs().back().ticket == 6 && totals.collected == 6
            && totals.overrun == 4 && totals.before_observation == 2
            && totals.next_ticket == 7,
        "already retained tickets are not duplicated; totals accumulate"
    );
    check(history.note_gap(12), "gap");
    check(!history.records().back().breadcrumbs, "a gap resolves no tickets");

    monitor::observation_history disabled(identity, 0);
    check(
        !disabled.add(observation) && disabled.breadcrumbs().empty(),
        "disabled history retains no breadcrumbs"
    );

    observation.status = monitor::observation_status::sampled;
    observation.sample = monitor::platform::process_sample {
        identity, { 4096, 8192, 0 }, 0, 13
    };
    observation.responsiveness = monitor::health::idle;
    observation.breadcrumbs = {};
    std::ostringstream quiet;
    monitor::write_console_observation(quiet, observation);
    check(
        quiet.str().find("breadcrumbs:") == std::string::npos,
        "no breadcrumb line when nothing new arrived"
    );
    for (std::uint64_t ticket = 1; ticket <= 10; ++ticket)
        observation.breadcrumbs.items.push_back({ ticket, crumb(ticket) });
    observation.breadcrumbs.unpublished = 1;
    std::ostringstream text;
    monitor::write_console_observation(text, observation);
    const auto line = text.str();
    check(
        line.find("breadcrumbs: +2 earlier #3 stream.started(source=7,arg0=3")
                != std::string::npos
            && line.find("#10 ") != std::string::npos
            && line.find(" unpublished=1") != std::string::npos,
        "console shows only new records with tickets and losses"
    );
}

} // namespace monitor_test
