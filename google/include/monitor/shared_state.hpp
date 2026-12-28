#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace monitor {

inline constexpr std::uint64_t shared_state_magic = 0x4d4f4e49544f5221ULL;
inline constexpr std::size_t heartbeat_channel_count = 4;
inline constexpr std::size_t breadcrumb_capacity = 128;
inline constexpr std::size_t process_name_capacity = 32;

/// One-based identifiers stored in shared memory. Use channel_index()
/// when accessing the zero-based heartbeat array.
enum class channel : std::uint8_t {
    main = 1,
    gui = 2,
    core = 3,
    worker = 4,
};

enum class event : std::uint16_t {
    configuration_loaded = 10,
    output_ready = 12,
    stream_started = 22,
    stream_stopped = 23,
};

/// Published process state. A watcher stops renewing its lease on stopping
/// or clean_exit, even if a heartbeat is still marked active.
enum class lifecycle : std::uint32_t {
    starting = 1,
    running = 2,
    stopping = 3,
    clean_exit = 4,
};

/// One producer event with a monotonic timestamp in nanoseconds. The event
/// ID determines how to interpret the two numeric arguments.
struct breadcrumb {
    std::uint64_t timestamp_ns {};
    std::uint16_t event_id {};
    std::uint16_t flags {};
    std::uint32_t source_id {};
    std::uint64_t arg0 {};
    std::uint64_t arg1 {};
};

/// Per-channel progress in nanoseconds. Readers use the revision to detect
/// a concurrent update across the individual atomic fields.
struct heartbeat_slot {
    std::atomic<std::uint64_t> timestamp_ns { 0 };
    std::atomic<std::uint64_t> sequence { 0 };
    std::atomic<std::uint64_t> expected_since_ns { 0 };
    std::atomic<std::uint64_t> revision { 0 };
    std::atomic<std::uint32_t> active { 0 };
    std::uint32_t reserved {};
};

/// A ticket identifies one use of a ring slot. Check publication before
/// accepting the fields so a concurrent overwrite cannot mix two records.
struct breadcrumb_slot {
    std::atomic<std::uint64_t> commit { 0 };
    std::atomic<std::uint64_t> ticket { 0 };
    std::atomic<std::uint64_t> timestamp_ns { 0 };
    std::atomic<std::uint64_t> arg0 { 0 };
    std::atomic<std::uint64_t> arg1 { 0 };
    std::atomic<std::uint32_t> source_id { 0 };
    std::atomic<std::uint32_t> event_and_flags { 0 };
};

/// Shared-memory layout read by the watcher. Validate the header and process
/// identity before reading channel or breadcrumb data.
struct shared_state {
    std::uint64_t magic { shared_state_magic };
    std::uint16_t header_size {};
    std::uint32_t total_size {};
    std::uint32_t pid {};
    std::uint32_t uid {};
    std::uint64_t process_start_ticks {};
    std::array<char, process_name_capacity> process_name {};
    std::atomic<std::uint32_t> process_lifecycle {
        static_cast<std::uint32_t>(lifecycle::starting)
    };
    std::atomic<std::uint32_t> watcher_present { 0 };
    std::atomic<std::uint64_t> watcher_lease_until_ns { 0 };
    std::atomic<std::uint64_t> breadcrumb_ticket { 0 };
    std::array<heartbeat_slot, heartbeat_channel_count> heartbeats {};
    std::array<breadcrumb_slot, breadcrumb_capacity> breadcrumbs {};
};

/// Map a channel to its zero-based slot. Invalid values return the slot count.
[[nodiscard]] constexpr std::size_t channel_index(channel value) noexcept {
    const auto raw = static_cast<std::uint8_t>(value);
    return raw == 0 || raw > heartbeat_channel_count
        ? heartbeat_channel_count
        : static_cast<std::size_t>(raw - 1U);
}

static_assert(sizeof(breadcrumb) == 32);
static_assert(std::is_standard_layout_v<shared_state>);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

} // namespace monitor
