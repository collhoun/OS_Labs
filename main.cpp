#include "allocators.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr std::size_t arenaSize = 16 * 1024 * 1024;
constexpr std::size_t slotCount = 4096;
constexpr int repetitions = 7;

class Arena {
public:
    Arena() : memory(mmap(nullptr, arenaSize, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) {
        if (memory == MAP_FAILED) {
            throw std::runtime_error("mmap failed");
        }
    }

    ~Arena() {
        munmap(memory, arenaSize);
    }

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    void* data() const {
        return memory;
    }

private:
    void* memory;
};

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Allocator>
void checkCommon(Allocator& allocator) {
    check(allocator.alloc(0) == nullptr, "Zero-size allocation");
    check(allocator.alloc(std::numeric_limits<std::size_t>::max()) == nullptr, "Oversized allocation");
    allocator.free(nullptr);

    auto* a = static_cast<unsigned char*>(allocator.alloc(33));
    auto* b = static_cast<unsigned char*>(allocator.alloc(99));
    if (!a || !b) {
        throw std::runtime_error("Small allocations failed");
    }
    std::memset(a, 0x11, 33);
    std::memset(b, 0x22, 99);
    check(std::all_of(a, a + 33, [](unsigned char value) { return value == 0x11; }), "Blocks overlap");
    check(std::all_of(b, b + 99, [](unsigned char value) { return value == 0x22; }), "Second block corrupted");
    void* aligned = allocator.alloc(sizeof(std::max_align_t));
    if (!aligned) {
        throw std::runtime_error("Aligned allocation failed");
    }
    void* candidate = aligned;
    std::size_t space = sizeof(std::max_align_t);
    check(std::align(alignof(std::max_align_t), sizeof(std::max_align_t), candidate, space) == aligned,
          "Pointer is not sufficiently aligned");
    allocator.free(a);
    allocator.free(b);
    allocator.free(aligned);
}

void runChecks() {
    Arena arena;
    FirstFitAllocator firstFit(arena.data(), arenaSize);
    checkCommon(firstFit);

    void* start = firstFit.alloc(256);
    void* middle = firstFit.alloc(512);
    void* end = firstFit.alloc(256);
    check(start && middle && end, "First-fit split failed");
    firstFit.free(start);
    auto* reused = firstFit.alloc(256);
    check(reused == start, "First fit did not reuse the first suitable block");
    firstFit.free(reused);
    firstFit.free(middle);
    auto* merged = firstFit.alloc(736);
    check(merged == start, "Adjacent free blocks were not merged");
    firstFit.free(merged);
    firstFit.free(end);
    void* almostWhole = firstFit.alloc(arenaSize - 64);
    check(almostWhole == start, "First fit did not recover the whole arena");
    firstFit.free(almostWhole);

    McKusickKarelsAllocator mk(arena.data(), arenaSize);
    checkCommon(mk);

    const long systemPageSize = sysconf(_SC_PAGESIZE);
    check(systemPageSize > 0, "Invalid system page size");
    const auto pageSize = static_cast<std::size_t>(systemPageSize);
    std::vector<void*> small;
    for (std::size_t i = 0; i <= pageSize / 128; ++i) {
        void* block = mk.alloc(96);
        check(block != nullptr, "Small size class was not refilled");
        small.push_back(block);
    }
    mk.free(small.front());
    check(mk.alloc(96) == small.front(), "Size class did not reuse a released block");
    for (void* block : small) {
        mk.free(block);
    }

    void* doublePageClass = mk.alloc(pageSize + 1);
    check(doublePageClass != nullptr, "Two-page size class failed");
    mk.free(doublePageClass);
    check(mk.alloc(pageSize + 1) == doublePageClass, "Two-page class did not reuse a block");
    mk.free(doublePageClass);

    auto* largeA = static_cast<std::byte*>(mk.alloc(2 * pageSize + 1));
    auto* largeB = static_cast<std::byte*>(mk.alloc(3 * pageSize + 1));
    if (!largeA || !largeB) {
        throw std::runtime_error("Page runs could not be allocated");
    }
    check(largeB == largeA + 3 * pageSize, "Large request was not rounded to three pages");
    largeA[2 * pageSize] = std::byte{1};
    largeB[3 * pageSize] = std::byte{2};
    check(largeA[2 * pageSize] == std::byte{1}, "Large blocks overlap");
    mk.free(largeA);
    mk.free(largeB);
    void* joined = mk.alloc(6 * pageSize + 1);
    check(joined == largeA, "Adjacent page runs were not reused together");
    mk.free(joined);
    check(mk.alloc(arenaSize) == nullptr, "Allocator ignored the arena limit");
}

struct Request {
    std::size_t slot;
    std::size_t size;
};

struct Batch {
    std::vector<std::size_t> releases;
    std::vector<Request> requests;
};

std::vector<Batch> makeWorkload(std::size_t minSize, std::size_t maxSize) {
    std::mt19937 random(42);
    std::uniform_int_distribution<std::size_t> sizes(minSize, maxSize);
    std::vector<std::size_t> order(slotCount);
    std::iota(order.begin(), order.end(), 0);

    std::vector<Batch> batches(6);
    for (std::size_t slot : order) {
        batches.front().requests.push_back({slot, sizes(random)});
    }
    std::shuffle(order.begin(), order.end(), random);
    const std::size_t group = slotCount / 4;
    for (std::size_t i = 0; i < order.size(); ++i) {
        Batch& batch = batches[1 + i / group];
        batch.releases.push_back(order[i]);
        batch.requests.push_back({order[i], sizes(random)});
    }
    batches.back().releases = order;
    return batches;
}

struct Slot {
    void* pointer = nullptr;
    std::size_t size = 0;
};

struct Results {
    double allocNs = 0;
    double freeNs = 0;
    std::size_t requests = 0;
    std::size_t failures = 0;
    std::size_t releases = 0;
    std::size_t peakBytes = 0;
};

template <typename Allocator>
Results runWorkload(Allocator& allocator, const std::vector<Batch>& batches) {
    using Clock = std::chrono::steady_clock;
    using Nanoseconds = std::chrono::duration<double, std::nano>;

    Results result;
    std::vector<Slot> slots(slotCount);
    std::vector<void*> toFree;
    toFree.reserve(slotCount);
    std::size_t liveBytes = 0;
    for (const Batch& batch : batches) {
        toFree.clear();
        for (std::size_t index : batch.releases) {
            Slot& slot = slots[index];
            if (slot.pointer) {
                toFree.push_back(slot.pointer);
                liveBytes -= slot.size;
                slot = {};
            }
        }
        if (!toFree.empty()) {
            const auto start = Clock::now();
            for (void* pointer : toFree) {
                allocator.free(pointer);
            }
            result.freeNs += Nanoseconds(Clock::now() - start).count();
            result.releases += toFree.size();
        }

        if (!batch.requests.empty()) {
            const auto start = Clock::now();
            for (const Request& request : batch.requests) {
                slots[request.slot].pointer = allocator.alloc(request.size);
            }
            result.allocNs += Nanoseconds(Clock::now() - start).count();
            result.requests += batch.requests.size();
        }
        for (const Request& request : batch.requests) {
            Slot& slot = slots[request.slot];
            if (slot.pointer) {
                slot.size = request.size;
                liveBytes += request.size;
            } else {
                ++result.failures;
            }
        }
        result.peakBytes = std::max(result.peakBytes, liveBytes);
    }
    return result;
}

template <typename Allocator>
Results measure(const std::vector<Batch>& batches) {
    Arena arena;
    Results total;
    for (int i = 0; i <= repetitions; ++i) {
        // Заранее обращаемся ко всем страницам, чтобы не учитывать их первое выделение.
        std::memset(arena.data(), 0, arenaSize);
        Allocator allocator(arena.data(), arenaSize);
        const Results current = runWorkload(allocator, batches);
        if (i == 0) {
            continue;
        }
        total.allocNs += current.allocNs;
        total.freeNs += current.freeNs;
        total.requests += current.requests;
        total.failures += current.failures;
        total.releases += current.releases;
        total.peakBytes = std::max(total.peakBytes, current.peakBytes);
    }
    return total;
}

void printAverageTime(double totalNs, std::size_t count) {
    std::cout << std::setw(12);
    if (count == 0) {
        std::cout << "n/a";
    } else {
        std::cout << totalNs / count;
    }
}

void printResults(const char* name, const Results& results) {
    std::cout << std::left << std::setw(15) << name << std::right;
    printAverageTime(results.allocNs, results.requests);
    printAverageTime(results.freeNs, results.releases);
    std::cout << std::setw(12) << 100.0 * results.peakBytes / arenaSize
              << std::setw(12) << results.failures / repetitions
              << std::setw(12) << results.requests / repetitions << '\n';
}

void compare(const char* name, std::size_t minSize, std::size_t maxSize) {
    const auto workload = makeWorkload(minSize, maxSize);
    std::cout << '\n' << name << " (" << minSize << ".." << maxSize << " B)\n"
              << std::left << std::setw(15) << "Allocator" << std::right
              << std::setw(12) << "alloc ns"
              << std::setw(12) << "free ns"
              << std::setw(12) << "peak use %"
              << std::setw(12) << "failures"
              << std::setw(12) << "requests" << '\n';
    printResults("first fit", measure<FirstFitAllocator>(workload));
    printResults("McKusick-Karels", measure<McKusickKarelsAllocator>(workload));
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--check") {
            runChecks();
            std::cout << "Allocator checks passed\n";
            return 0;
        }
        if (argc != 1) {
            std::cerr << "Usage: " << argv[0] << " [--check]\n";
            return 1;
        }
        std::cout << std::fixed << std::setprecision(2)
                  << "16 MiB per allocator, " << repetitions << " measured runs per scenario\n";
        compare("Small blocks", 96, 96);
        compare("Mixed sizes", 16, 12000);
        compare("Large blocks", 9000, 9000);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
