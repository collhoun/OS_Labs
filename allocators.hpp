#pragma once

#include <cstddef>

class FirstFitAllocator {
public:
    FirstFitAllocator(void* memory, std::size_t capacity);
    void* alloc(std::size_t size);
    void free(void* pointer);

private:
    struct alignas(std::max_align_t) Block {
        std::size_t size;
        Block* next;
    };

    Block* freeList = nullptr;
};

class McKusickKarelsAllocator {
public:
    McKusickKarelsAllocator(void* memory, std::size_t capacity);
    void* alloc(std::size_t size);
    void free(void* pointer);

private:
    struct FreeBlock {
        FreeBlock* next;
    };

    enum class PageKind { Free, Small, Large, Continuation };

    struct Page {
        PageKind kind = PageKind::Free;
        std::size_t size = 0; // Номер класса или число страниц крупного блока.
    };

    static constexpr std::size_t smallestBlock = alignof(std::max_align_t);
    static constexpr std::size_t classCount = sizeof(std::size_t) * 8;

    std::size_t reservePages(std::size_t count);
    std::size_t pagesFor(std::size_t size) const;

    Page* pages = nullptr;
    std::byte* start = nullptr;
    std::size_t pageSize = 0;
    std::size_t pageCount = 0;
    std::size_t firstFree = 0;
    FreeBlock* freeLists[classCount]{};
};
