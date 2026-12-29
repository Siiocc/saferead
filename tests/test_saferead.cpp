// Dependency-free tests: exits non-zero if any CHECK fails.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "saferead/saferead.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

using namespace saferead;

namespace {
int g_checks = 0, g_failed = 0;
#define CHECK(x) \
    do { \
        ++g_checks; \
        if (!(x)) { ++g_failed; std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } \
    } while (0)

constexpr std::size_t kPage = 4096;

struct Block {
    std::byte* base;
    std::size_t size;
    explicit Block(std::size_t bytes, DWORD protect = PAGE_READWRITE)
        : base(static_cast<std::byte*>(::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, protect))), size(bytes) {
        if (base == nullptr) { std::puts("VirtualAlloc failed"); std::exit(2); }
    }
    ~Block() { ::VirtualFree(base, 0, MEM_RELEASE); }
    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;
    [[nodiscard]] Address at(std::size_t off = 0) const { return reinterpret_cast<Address>(base) + off; }
    void protect(DWORD p, std::size_t off = 0, std::size_t len = 0) {
        DWORD old = 0;
        CHECK(::VirtualProtect(base + off, len != 0 ? len : size, p, &old) != 0);
    }
    [[nodiscard]] bool guarded() const {
        MEMORY_BASIC_INFORMATION mbi{};
        return ::VirtualQuery(base, &mbi, sizeof(mbi)) != 0 && (mbi.Protect & PAGE_GUARD) != 0;
    }
};

Status status(Reader& r, Address a, std::size_t n = 4) {
    std::byte buf[64];
    return r.read_bytes(a, std::span(buf, n));
}

void reads_valid_memory() {
    Reader r;
    struct Pod { int a; double b; char c[40]; } pod{7, 2.5, "hello"};
    const auto v = r.read<Pod>(reinterpret_cast<Address>(&pod));
    CHECK(v && v->a == 7 && v->b == 2.5 && v->c[4] == 'o');
    CHECK(status(r, 0x1, 0) == Status::Ok); // empty read is a no-op
}

void refuses_bad_addresses() {
    Reader r;
    CHECK(!r.read<int>(0)); // a literal 0 must compile
    CHECK(status(r, 0) == Status::BadAddress);
    CHECK(status(r, 0xFFFF) == Status::BadAddress);
    CHECK(status(r, 0x0000800000000000ull) == Status::BadAddress);
    CHECK(status(r, 0x00007FFFFFFFFFFEull) == Status::BadAddress);
    CHECK(status(r, ~Address{0}) == Status::BadAddress); // wraps
    Block noaccess(kPage, PAGE_NOACCESS);
    CHECK(status(r, noaccess.at()) == Status::Unreadable);
    Block execute_only(kPage, PAGE_EXECUTE);
    CHECK(status(r, execute_only.at()) == Status::Unreadable);
    void* reserved = ::VirtualAlloc(nullptr, kPage, MEM_RESERVE, PAGE_READWRITE);
    CHECK(status(r, reinterpret_cast<Address>(reserved)) == Status::Unreadable);
    ::VirtualFree(reserved, 0, MEM_RELEASE);
}

void refuses_range_crossing_into_bad_page() {
    Reader r;
    Block b(2 * kPage);
    b.protect(PAGE_NOACCESS, kPage, kPage);
    CHECK(status(r, b.at(kPage - 4), 4) == Status::Ok);
    CHECK(status(r, b.at(kPage - 4), 5) == Status::Unreadable);
    CHECK(status(r, b.at(kPage - 32), 64) == Status::Unreadable);
}

void caches_validated_regions() {
    Reader r;
    Block b(2 * kPage);
    for (std::size_t i = 0; i < 100; ++i) CHECK(status(r, b.at(i * 64)) == Status::Ok);
    CHECK(r.stats().misses == 1);
    CHECK(r.stats().cache_hits == 99);
    r.clear();
    CHECK(status(r, b.at()) == Status::Ok);
    CHECK(r.stats().misses == 2);
}

void survives_changes_after_caching() {
    for (std::size_t n : {4u, 64u}) { // byte loop and memcpy paths
        Reader r;
        Block b(kPage);
        CHECK(status(r, b.at(), n) == Status::Ok);
        CHECK(::VirtualFree(b.base, kPage, MEM_DECOMMIT) != 0);
        CHECK(status(r, b.at(), n) == Status::Faulted);    // stale hit, caught
        CHECK(status(r, b.at(), n) == Status::Unreadable); // re-validated
        Block c(kPage);
        CHECK(status(r, c.at(), n) == Status::Ok);
        c.protect(PAGE_NOACCESS);
        CHECK(status(r, c.at(), n) == Status::Faulted);
    }
}

void correct_with_more_regions_than_slots() {
    Reader r;
    std::vector<std::unique_ptr<Block>> blocks;
    for (std::size_t i = 0; i < Reader::kCacheSlots * 2; ++i) {
        blocks.push_back(std::make_unique<Block>(kPage));
        *reinterpret_cast<std::size_t*>(blocks.back()->base) = i;
    }
    for (int round = 0; round < 3; ++round) {
        for (std::size_t i = 0; i < blocks.size(); ++i) CHECK(r.read<std::size_t>(blocks[i]->at()) == i);
    }
}

void negative_cache_expires() {
    Reader r({.negative_ttl_ms = 200});
    Block b(kPage, PAGE_NOACCESS);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(status(r, b.at()) == Status::Unreadable);
    CHECK(status(r, b.at()) == Status::Unreadable);
    // Only meaningful if the machine did not stall past the TTL in between.
    if (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(150)) {
        CHECK(r.stats().misses == 1);
        CHECK(r.stats().negative_hits == 1);
    }
    b.protect(PAGE_READWRITE);
    ::Sleep(260);
    CHECK(status(r, b.at()) == Status::Ok);

    Reader off({.negative_ttl_ms = 0});
    b.protect(PAGE_NOACCESS);
    for (int i = 0; i < 5; ++i) CHECK(status(off, b.at()) == Status::Unreadable);
    CHECK(off.stats().misses == 5 && off.stats().negative_hits == 0);
}

void guard_is_preserved() {
    {   // A guard present before the first read is never touched.
        Reader r;
        Block b(kPage, PAGE_READWRITE | PAGE_GUARD);
        for (int i = 0; i < 3; ++i) CHECK(status(r, b.at()) == Status::Unreadable);
        CHECK(b.guarded());
        b.protect(PAGE_READWRITE);
        CHECK(status(r, b.at()) == Status::Ok); // readable at once, no TTL
    }
    {   // One installed after caching is consumed once, re-armed, then watched.
        Reader r;
        Block b(kPage);
        CHECK(status(r, b.at()) == Status::Ok);
        b.protect(PAGE_READWRITE | PAGE_GUARD);
        CHECK(status(r, b.at()) == Status::Faulted);
        CHECK(b.guarded());
        for (int i = 0; i < 5; ++i) {
            CHECK(status(r, b.at()) == Status::Unreadable);
            b.protect(PAGE_READWRITE);
            CHECK(status(r, b.at()) == Status::Ok);
            b.protect(PAGE_READWRITE | PAGE_GUARD);
            CHECK(status(r, b.at()) == Status::Unreadable); // not consumed
            CHECK(b.guarded());
        }
        CHECK(r.stats().sentinel_reads >= 15);
    }
    {   // Without sentinels every stale hit consumes the guard, but re-arms it.
        Reader r({.negative_ttl_ms = 0, .guard_sentinels = false});
        Block b(kPage);
        for (int i = 0; i < 3; ++i) {
            b.protect(PAGE_READWRITE);
            CHECK(status(r, b.at()) == Status::Ok);
            b.protect(PAGE_READWRITE | PAGE_GUARD);
            CHECK(status(r, b.at()) == Status::Faulted);
            CHECK(b.guarded());
        }
    }
}

void concurrent_guard_toggling() {
    for (bool sentinels : {true, false}) {
        Reader r({.negative_ttl_ms = 0, .guard_sentinels = sentinels});
        Block b(kPage);
        *reinterpret_cast<std::uint32_t*>(b.base) = 0xC0DE1234u;
        std::atomic<bool> stop{false};
        std::atomic<int> wrong{0}, reads{0};
        std::vector<std::thread> readers;
        for (int i = 0; i < 4; ++i) {
            readers.emplace_back([&] {
                while (!stop.load(std::memory_order_relaxed)) {
                    const auto v = r.read<std::uint32_t>(b.at());
                    if (v && *v != 0xC0DE1234u) ++wrong;
                    ++reads;
                    std::this_thread::yield(); // do not starve the toggling thread on small machines
                }
            });
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int cycles = 0;
        for (; cycles < 3000 && std::chrono::steady_clock::now() < deadline; ++cycles) {
            DWORD old = 0;
            ::VirtualProtect(b.base, kPage, PAGE_READWRITE | PAGE_GUARD, &old);
            std::this_thread::yield();
            ::VirtualProtect(b.base, kPage, PAGE_READWRITE, &old);
            std::this_thread::yield();
        }
        stop = true;
        for (auto& t : readers) t.join();
        CHECK(cycles >= 100);
        CHECK(reads > 0);
        CHECK(wrong == 0);
        b.protect(PAGE_READWRITE | PAGE_GUARD);
        CHECK(status(r, b.at()) != Status::Ok);
        CHECK(b.guarded());
    }
}
} // namespace

int main() {
    const struct { const char* name; void (*fn)(); } tests[] = {
#define T(f) {#f, f}
        T(reads_valid_memory), T(refuses_bad_addresses), T(refuses_range_crossing_into_bad_page),
        T(caches_validated_regions), T(survives_changes_after_caching), T(correct_with_more_regions_than_slots),
        T(negative_cache_expires), T(guard_is_preserved), T(concurrent_guard_toggling),
    };
    for (const auto& t : tests) {
        std::printf("%s\n", t.name);
        std::fflush(stdout);
        t.fn();
    }
    std::printf("%zu tests, %d checks, %d failed\n", std::size(tests), g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
