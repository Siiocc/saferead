// Cost of one 8-byte read at the start of a resident region of growing size.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "saferead/saferead.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
// Median ns per call over batches that each last long enough to time with QPC.
template <typename F>
double median_ns(F&& f) {
    LARGE_INTEGER freq, a, b;
    ::QueryPerformanceFrequency(&freq);
    const auto batch = [&](long long n) {
        ::QueryPerformanceCounter(&a);
        for (long long i = 0; i < n; ++i) f();
        ::QueryPerformanceCounter(&b);
        return static_cast<double>(b.QuadPart - a.QuadPart) * 1e9 / static_cast<double>(freq.QuadPart);
    };
    long long n = 1;
    while (batch(n) < 200'000.0) n *= 2; // at least 0.2 ms per batch
    std::vector<double> v;
    for (int i = 0; i < 201; ++i) v.push_back(batch(n) / static_cast<double>(n));
    std::nth_element(v.begin(), v.begin() + 100, v.end());
    return v[100];
}
} // namespace

int main() {
    volatile std::uint64_t sink = 0;
    std::printf("%10s %18s %18s %18s\n", "region", "VirtualQuery+read", "saferead (guard)", "saferead (cached)");
    for (std::size_t kib : {4u, 64u, 1024u, 16384u, 65536u}) {
        const std::size_t bytes = kib * 1024;
        auto* p = static_cast<std::byte*>(::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (p == nullptr) return 1;
        std::memset(p, 1, bytes);
        const auto addr = reinterpret_cast<saferead::Address>(p);

        const double vq = median_ns([&] {
            MEMORY_BASIC_INFORMATION mbi;
            if (::VirtualQuery(p, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
                sink = *reinterpret_cast<const volatile std::uint64_t*>(p);
            }
        });
        saferead::Reader cached;
        const double hit = median_ns([&] { sink = cached.read<std::uint64_t>(addr).value_or(0); });

        saferead::Reader watched;
        DWORD old = 0;
        ::VirtualProtect(p, 4096, PAGE_READWRITE | PAGE_GUARD, &old);
        (void)watched.read<std::uint64_t>(addr); // sees the guard: page is now re-checked on every read
        ::VirtualProtect(p, 4096, PAGE_READWRITE, &old);
        sink = *reinterpret_cast<const volatile std::uint64_t*>(p); // make it resident again
        const double sentinel = median_ns([&] { sink = watched.read<std::uint64_t>(addr).value_or(0); });

        std::printf("%6zu KiB %15.0f ns %15.0f ns %15.0f ns\n", kib, vq, sentinel, hit);
        ::VirtualFree(p, 0, MEM_RELEASE);
    }
    return 0;
}
