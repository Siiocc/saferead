# saferead

Fast in-process memory reads that report a bad address instead of crashing. For injected DLLs, mods, profilers and debug overlays that read memory they do not own.

Windows x64, MSVC, C++20. No dependencies. Read-only: it never writes to the target memory.

```cpp
#include <saferead/saferead.hpp>

saferead::Reader reader;                     // share one between threads
if (auto hp = reader.read<int>(address)) {   // std::optional<int>
    use(*hp);
}
saferead::Status s = reader.read_bytes(address, buffer);  // when you need the reason
```

## Why not just call VirtualQuery?

`VirtualQuery` reports a region's size, so its cost grows with the run of resident pages after the address. saferead remembers validated regions and guards the copy with SEH in case the memory changes afterwards.

Median time of one 8-byte read at the start of a resident region (`saferead_bench`, one Windows 11 desktop; expect different numbers on yours):

| Region | VirtualQuery + read | saferead, guard region | saferead, cached |
|---:|---:|---:|---:|
| 4 KiB | 198 ns | 295 ns | 29 ns |
| 1 MiB | 1.9 µs | 304 ns | 30 ns |
| 16 MiB | 31 µs | 295 ns | 32 ns |
| 64 MiB | 130 µs | 290 ns | 30 ns |

Reads cycling through more than 16 regions miss the cache and cost slightly more than plain `VirtualQuery`.

## Guard pages

Reading a `PAGE_GUARD` page clears its one-shot guard, which can break the code that set it. saferead:

- refuses pages it can see are guarded, without touching them;
- re-arms a guard it consumed by accident;
- from then on re-checks that region on every read, using `QueryWorkingSetEx` (constant cost). It tracks the 8 most recent such regions.

## Limits

- **Guard protection is best effort.** Another thread can set a guard between the check and the copy. The read then consumes it and re-arms it, and the owner may miss a hit in that window. If the owner removes the guard at that same moment, re-arming can put it back.
- **No snapshots.** A read can tear if another thread is writing. Reused memory reads fine but holds someone else's data.
- **New memory may be refused briefly.** An address found unreadable stays refused for up to `negative_ttl_ms` (100 ms by default, 0 disables this).
- **Vectored exception handlers and debuggers** see caught faults first.
- **Clang-cl and MinGW are not supported.**

## Use it

```cmake
add_subdirectory(saferead)          # or, after installing: find_package(saferead CONFIG REQUIRED)
target_link_libraries(app PRIVATE saferead::saferead)
```

Build and test:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Extracted from [Vespera](https://github.com/Siiocc/vespera), which has the full experiments. MIT license.
