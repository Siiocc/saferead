#pragma once
// saferead - fast in-process memory reads that report bad addresses instead of
// crashing. Windows x64, MSVC, C++20. See README.md for the guarantees.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <span>
#include <type_traits>

namespace saferead {

using Address = std::uintptr_t;

enum class Status : std::uint8_t {
    Ok,
    BadAddress, // null page, wraps around, or outside user address space
    Unreadable, // refused before touching it: free, reserved, no-access or guarded
    Faulted,    // changed after validation; the fault was caught during the copy
};

struct Options {
    // How long a region found unreadable is refused without asking the OS
    // again. Memory newly allocated there stays refused for up to this long.
    // 0 disables it.
    std::uint32_t negative_ttl_ms{100};
    // Re-check regions where PAGE_GUARD was seen on every read, instead of
    // trusting the cache.
    bool guard_sentinels{true};
};

struct Stats {
    std::uint64_t cache_hits{0};     // served by a validated region
    std::uint64_t negative_hits{0};  // refused by a remembered bad region
    std::uint64_t misses{0};         // validated with VirtualQuery
    std::uint64_t sentinel_reads{0}; // re-checked guard regions
};

// Thread-safe: one Reader may be shared by any number of threads. No read
// allocates or throws.
class Reader {
public:
    static constexpr std::size_t kCacheSlots = 16;
    static constexpr std::size_t kSentinelSlots = 8;

    explicit Reader(Options options = {}) noexcept : options_(options) {}
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // Copies out.size() bytes from addr. On Faulted, `out` may be partly
    // written; on every other failure it is untouched.
    [[nodiscard]] Status read_bytes(Address addr, std::span<std::byte> out) noexcept;

    template <typename T>
        requires(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>)
    [[nodiscard]] std::optional<T> read(Address addr) noexcept {
        T value{};
        if (read_bytes(addr, std::as_writable_bytes(std::span<T, 1>{&value, 1})) != Status::Ok) {
            return std::nullopt;
        }
        return value;
    }

    // Forgets all cached regions and sentinels.
    void clear() noexcept;
    [[nodiscard]] Stats stats() const noexcept;

private:
    enum class Slot : std::uint8_t { Empty, Valid, Invalid };
    struct Region {
        Address begin{0};
        Address end{0}; // exclusive
        Slot state{Slot::Empty};
        std::uint64_t expire_ms{0}; // Invalid only
        [[nodiscard]] bool overlaps(Address first, Address last) const noexcept {
            return state != Slot::Empty && first < end && last >= begin;
        }
    };

    [[nodiscard]] Slot lookup(Address first, Address last) const noexcept;
    void remember(const Region& region) noexcept;
    void evict(Address first, Address last) noexcept;
    [[nodiscard]] bool is_sentinel(Address first, Address last) const noexcept;
    void add_sentinel(Address begin, Address end) noexcept;
    [[nodiscard]] Status copy(Address addr, std::span<std::byte> out, bool evict_on_fault) noexcept;

    const Options options_;
    mutable std::shared_mutex mutex_; // guards the two rings
    std::array<Region, kCacheSlots> cache_{};
    std::size_t cache_next_{0};
    std::array<Region, kSentinelSlots> sentinels_{};
    std::size_t sentinel_next_{0};
    std::atomic<bool> any_sentinel_{false};
    std::atomic<std::uint64_t> hits_{0}, negative_hits_{0}, misses_{0}, sentinel_reads_{0};
};

} // namespace saferead
