#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include "saferead/saferead.hpp"
#include "seh_copy.h"

#include <chrono>
#include <mutex>

namespace saferead {
namespace {

constexpr Address kFirstUserAddress = 0x10000;
constexpr Address kLastUserAddress = 0x00007FFFFFFFFFFFull;
constexpr Address kPageSize = 4096; // fixed on x64 Windows
constexpr std::size_t kMaxPageChecks = 8;

std::uint64_t now_ms() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool readable(DWORD protect) noexcept {
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    switch (protect & 0xFFu) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return true;
    default: return false;
    }
}

struct Validation {
    bool ok{false};
    bool guarded{false};
    Address begin{0}; // the readable run on success, the refused region otherwise
    Address end{0};
};

// VirtualQuery over [first, last]. Its cost grows with the resident run after
// `first`, which is why results are cached.
Validation validate(Address first, Address last) noexcept {
    Validation v;
    for (Address cursor = first; cursor <= last;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) return {};
        const auto begin = reinterpret_cast<Address>(mbi.BaseAddress);
        const Address end = begin + mbi.RegionSize;
        if (mbi.State != MEM_COMMIT || !readable(mbi.Protect)) {
            return {false, mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) != 0, begin, end};
        }
        if (end <= cursor) return {};
        if (cursor == first) v.begin = begin;
        v.end = cursor = end;
    }
    v.ok = true;
    return v;
}

// Checks only the touched pages, at constant cost. A guarded page is never
// reported Valid. false means "unknown, ask VirtualQuery".
bool pages_readable(Address first, Address last) noexcept {
    PSAPI_WORKING_SET_EX_INFORMATION info[kMaxPageChecks]{};
    const Address page = first & ~(kPageSize - 1);
    const std::size_t count = static_cast<std::size_t>((last - page) / kPageSize) + 1;
    if (count > kMaxPageChecks) return false;
    for (std::size_t i = 0; i < count; ++i) info[i].VirtualAddress = reinterpret_cast<PVOID>(page + i * kPageSize);
    if (::K32QueryWorkingSetEx(::GetCurrentProcess(), info, static_cast<DWORD>(count * sizeof(info[0]))) == 0) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& a = info[i].VirtualAttributes;
        if (a.Valid == 0 || !readable(static_cast<DWORD>(a.Win32Protection))) return false;
    }
    return true;
}

// Reading a guard page clears its one-shot guard; put it back for its owner.
void rearm_guard(Address addr) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (addr == 0 || ::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return;
    }
    DWORD old = 0;
    ::VirtualProtect(reinterpret_cast<LPVOID>(addr), 1, mbi.Protect | PAGE_GUARD, &old);
}

} // namespace

Status Reader::read_bytes(Address addr, std::span<std::byte> out) noexcept {
    if (out.empty()) return Status::Ok;
    const Address last = addr + out.size() - 1;
    if (addr < kFirstUserAddress || last < addr || last > kLastUserAddress) return Status::BadAddress;

    if (options_.guard_sentinels && is_sentinel(addr, last)) {
        sentinel_reads_.fetch_add(1, std::memory_order_relaxed);
        if (!pages_readable(addr, last) && !validate(addr, last).ok) return Status::Unreadable;
        return copy(addr, out, false);
    }

    switch (lookup(addr, last)) {
    case Slot::Valid: hits_.fetch_add(1, std::memory_order_relaxed); break;
    case Slot::Invalid: negative_hits_.fetch_add(1, std::memory_order_relaxed); return Status::Unreadable;
    case Slot::Empty: {
        misses_.fetch_add(1, std::memory_order_relaxed);
        const Validation v = validate(addr, last);
        if (!v.ok) {
            if (v.guarded && options_.guard_sentinels) {
                add_sentinel(v.begin, v.end);
            } else if (options_.negative_ttl_ms != 0) {
                remember({v.begin, v.end, Slot::Invalid, now_ms() + options_.negative_ttl_ms});
            }
            return Status::Unreadable;
        }
        remember({v.begin, v.end, Slot::Valid, 0});
        break;
    }
    }
    return copy(addr, out, true);
}

// Memory can change between validation and copy, so the copy itself is guarded.
Status Reader::copy(Address addr, std::span<std::byte> out, bool evict_on_fault) noexcept {
    unsigned long code = 0;
    std::uintptr_t fault = 0;
    if (saferead_seh_copy(out.data(), reinterpret_cast<const void*>(addr), out.size(), &code, &fault) != 0) {
        return Status::Ok;
    }
    if (evict_on_fault) evict(addr, addr + out.size() - 1);
    if (code == static_cast<unsigned long>(EXCEPTION_GUARD_PAGE)) {
        rearm_guard(fault);
        if (options_.guard_sentinels && fault != 0) {
            const Address page = fault & ~(kPageSize - 1);
            add_sentinel(page, page + kPageSize);
        }
    }
    return Status::Faulted;
}

Reader::Slot Reader::lookup(Address first, Address last) const noexcept {
    Slot result = Slot::Empty;
    std::uint64_t now = 0; // only read when an Invalid slot matches
    std::shared_lock lock(mutex_);
    for (const Region& r : cache_) {
        if (r.state == Slot::Valid) {
            if (first >= r.begin && last < r.end) result = Slot::Valid;
        } else if (r.overlaps(first, last)) {
            if (now == 0) now = now_ms();
            if (now < r.expire_ms) return Slot::Invalid;
        }
    }
    return result;
}

void Reader::remember(const Region& region) noexcept {
    if (region.end <= region.begin) return;
    std::unique_lock lock(mutex_);
    for (Region& r : cache_) {
        if (r.state != Slot::Empty && r.begin == region.begin) {
            r = region;
            return;
        }
    }
    cache_[cache_next_] = region;
    cache_next_ = (cache_next_ + 1) % kCacheSlots;
}

void Reader::evict(Address first, Address last) noexcept {
    std::unique_lock lock(mutex_);
    for (Region& r : cache_) {
        if (r.state == Slot::Valid && r.overlaps(first, last)) r = Region{};
    }
}

bool Reader::is_sentinel(Address first, Address last) const noexcept {
    if (!any_sentinel_.load(std::memory_order_acquire)) return false; // usual case: no lock
    std::shared_lock lock(mutex_);
    for (const Region& r : sentinels_) {
        if (r.overlaps(first, last)) return true;
    }
    return false;
}

void Reader::add_sentinel(Address begin, Address end) noexcept {
    if (end <= begin) return;
    std::unique_lock lock(mutex_);
    for (Region& r : cache_) {
        if (r.state == Slot::Valid && r.overlaps(begin, end - 1)) r = Region{};
    }
    for (const Region& r : sentinels_) {
        if (r.state != Slot::Empty && r.begin <= begin && end <= r.end) return;
    }
    sentinels_[sentinel_next_] = Region{begin, end, Slot::Valid, 0};
    sentinel_next_ = (sentinel_next_ + 1) % kSentinelSlots;
    any_sentinel_.store(true, std::memory_order_release);
}

void Reader::clear() noexcept {
    std::unique_lock lock(mutex_);
    cache_.fill({});
    sentinels_.fill({});
    cache_next_ = sentinel_next_ = 0;
    any_sentinel_.store(false, std::memory_order_release);
}

Stats Reader::stats() const noexcept {
    return {hits_.load(std::memory_order_relaxed), negative_hits_.load(std::memory_order_relaxed),
            misses_.load(std::memory_order_relaxed), sentinel_reads_.load(std::memory_order_relaxed)};
}

} // namespace saferead
