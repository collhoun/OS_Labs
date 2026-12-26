#include "allocators.hpp"

#include <functional>
#include <limits>
#include <new>
#include <stdexcept>
#include <unistd.h>

FirstFitAllocator::FirstFitAllocator(void* memory, std::size_t capacity) {
    capacity -= capacity % alignof(Block);
    if (capacity >= sizeof(Block) + alignof(Block)) {
        freeList = new (memory) Block{capacity, nullptr};
    }
}

void* FirstFitAllocator::alloc(std::size_t size) {
    constexpr std::size_t alignment = alignof(Block);
    if (size == 0 || size > std::numeric_limits<std::size_t>::max() - sizeof(Block) - (alignment - 1)) {
        return nullptr;
    }
    const std::size_t alignedSize = (size + alignment - 1) / alignment * alignment;
    const std::size_t required = sizeof(Block) + alignedSize;

    Block** link = &freeList;
    while (*link && (*link)->size < required) {
        link = &(*link)->next;
    }
    if (!*link) {
        return nullptr;
    }

    Block* block = *link;
    auto* address = reinterpret_cast<std::byte*>(block);
    const std::size_t remaining = block->size - required;
    if (remaining >= sizeof(Block) + alignment) {
        *link = new (address + required) Block{remaining, block->next};
        block->size = required;
    } else {
        *link = block->next;
    }
    return address + sizeof(Block);
}

void FirstFitAllocator::free(void* pointer) {
    if (!pointer) {
        return;
    }

    auto* address = static_cast<std::byte*>(pointer) - sizeof(Block);
    auto* block = reinterpret_cast<Block*>(address);
    Block* previous = nullptr;
    Block* next = freeList;
    while (next && std::less<Block*>{}(next, block)) {
        previous = next;
        next = next->next;
    }

    // Упорядоченный список позволяет проверить только двух соседей.
    block->next = next;
    if (next && address + block->size == reinterpret_cast<std::byte*>(next)) {
        block->size += next->size;
        block->next = next->next;
    }
    if (!previous) {
        freeList = block;
    } else if (reinterpret_cast<std::byte*>(previous) + previous->size == address) {
        previous->size += block->size;
        previous->next = block->next;
    } else {
        previous->next = block;
    }
}

McKusickKarelsAllocator::McKusickKarelsAllocator(void* memory, std::size_t capacity) {
    const long systemPageSize = sysconf(_SC_PAGESIZE);
    if (systemPageSize < static_cast<long>(smallestBlock)) {
        throw std::runtime_error("Cannot determine page size");
    }
    pageSize = static_cast<std::size_t>(systemPageSize);
    const std::size_t totalPages = capacity / pageSize;
    if (totalPages == 0) {
        return;
    }

    // Таблица страниц занимает начало той же области, что и данные.
    const std::size_t metadataPages = pagesFor(totalPages * sizeof(Page));
    if (metadataPages >= totalPages) {
        return;
    }
    pageCount = totalPages - metadataPages;
    pages = new (memory) Page[pageCount];
    start = static_cast<std::byte*>(memory) + metadataPages * pageSize;
}

std::size_t McKusickKarelsAllocator::pagesFor(std::size_t size) const {
    return 1 + (size - 1) / pageSize;
}

std::size_t McKusickKarelsAllocator::reservePages(std::size_t count) {
    if (count > pageCount - firstFree) {
        return pageCount;
    }
    std::size_t consecutive = 0;
    for (std::size_t i = firstFree; i < pageCount; ++i) {
        if (pages[i].kind != PageKind::Free) {
            consecutive = 0;
            continue;
        }
        ++consecutive;
        if (consecutive == count) {
            const std::size_t begin = i + 1 - count;
            for (std::size_t j = begin; j <= i; ++j) {
                pages[j].kind = PageKind::Continuation;
            }
            while (firstFree < pageCount && pages[firstFree].kind != PageKind::Free) {
                ++firstFree;
            }
            return begin;
        }
    }
    return pageCount;
}

void* McKusickKarelsAllocator::alloc(std::size_t size) {
    if (size == 0) {
        return nullptr;
    }

    if (size > 2 * pageSize) {
        const std::size_t count = pagesFor(size);
        const std::size_t index = reservePages(count);
        if (index == pageCount) {
            return nullptr;
        }
        pages[index] = {PageKind::Large, count};
        return start + index * pageSize;
    }

    std::size_t bucket = 0;
    std::size_t blockSize = smallestBlock;
    while (blockSize < size) {
        blockSize *= 2;
        ++bucket;
    }

    FreeBlock* block = freeLists[bucket];
    if (!block) {
        const std::size_t count = pagesFor(blockSize);
        const std::size_t index = reservePages(count);
        if (index == pageCount) {
            return nullptr;
        }
        pages[index] = {PageKind::Small, bucket};
        auto* address = start + index * pageSize;
        block = new (address) FreeBlock{nullptr};
        for (std::size_t offset = blockSize; offset < count * pageSize; offset += blockSize) {
            block = new (address + offset) FreeBlock{block};
        }
    }
    freeLists[bucket] = block->next;
    return block;
}

void McKusickKarelsAllocator::free(void* pointer) {
    if (!pointer) {
        return;
    }
    auto* address = static_cast<std::byte*>(pointer);
    const std::size_t index = (address - start) / pageSize;
    const Page page = pages[index];
    if (page.kind == PageKind::Large) {
        for (std::size_t i = index; i < index + page.size; ++i) {
            pages[i] = {};
        }
        if (index < firstFree) {
            firstFree = index;
        }
    } else if (page.kind == PageKind::Small) {
        freeLists[page.size] = new (address) FreeBlock{freeLists[page.size]};
    }
}
