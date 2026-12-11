#include "hook_chain_trampoline.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace cabbird {
namespace {

constexpr std::size_t kJumpInstructionSize = 6;
constexpr std::size_t kSlotSize = 8;
constexpr std::size_t kPagePairSize = 2;

static_assert(sizeof(void*) == 8);
static_assert(sizeof(std::atomic<void*>) == kSlotSize);
static_assert(alignof(std::atomic<void*>) <= kSlotSize);
static_assert(std::atomic<void*>::is_always_lock_free);

[[nodiscard]] bool FitsDisp32(const std::byte* instruction_end, const std::byte* target) noexcept {
    const auto distance = reinterpret_cast<std::intptr_t>(target) -
        reinterpret_cast<std::intptr_t>(instruction_end);
    return distance >= std::numeric_limits<std::int32_t>::min() &&
        distance <= std::numeric_limits<std::int32_t>::max();
}

}  // namespace

struct HookChainTrampoline::PagePair {
    std::byte* code{};
    std::byte* data{};
    std::size_t slot_count{};
    std::size_t next_slot{};
};

HookChainTrampoline::~HookChainTrampoline() {
    // Keep executable and data pages mapped after the manager is gone because
    // a thread may already have branched through a returned slot.
    for (PagePair* pair : pages_) delete pair;
}

HookChainTrampoline::PagePair* HookChainTrampoline::AddPagePair() noexcept {
    if (page_size_ == 0 || page_size_ < kSlotSize) return nullptr;
    const std::size_t slot_count = page_size_ / kSlotSize;
    if (slot_count == 0 || page_size_ > (std::numeric_limits<std::size_t>::max() / kPagePairSize)) {
        return nullptr;
    }

    void* allocation = VirtualAlloc(
        nullptr, page_size_ * kPagePairSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (allocation == nullptr) return nullptr;

    auto* pair = new (std::nothrow) PagePair{
        static_cast<std::byte*>(allocation),
        static_cast<std::byte*>(allocation) + page_size_,
        slot_count,
        0,
    };
    if (pair == nullptr) {
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }

    for (std::size_t index = 0; index < slot_count; ++index) {
        auto* instruction = pair->code + index * kSlotSize;
        auto* target_storage = pair->data + index * kSlotSize;
        if (!FitsDisp32(instruction + kJumpInstructionSize, target_storage)) {
            delete pair;
            VirtualFree(allocation, 0, MEM_RELEASE);
            return nullptr;
        }

        const std::byte opcode[] = {
            std::byte{0xff}, std::byte{0x25}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
            std::byte{0xcc}, std::byte{0xcc},
        };
        std::memcpy(instruction, opcode, sizeof(opcode));
        const auto displacement = static_cast<std::int32_t>(
            reinterpret_cast<std::intptr_t>(target_storage) -
            reinterpret_cast<std::intptr_t>(instruction + kJumpInstructionSize));
        std::memcpy(instruction + 2, &displacement, sizeof(displacement));

        auto* target = std::construct_at(reinterpret_cast<std::atomic<void*>*>(target_storage));
        target->store(nullptr, std::memory_order_relaxed);
    }

    DWORD previous_protection{};
    if (!VirtualProtect(pair->code, page_size_, PAGE_EXECUTE_READ, &previous_protection)) {
        delete pair;
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    if (!FlushInstructionCache(GetCurrentProcess(), pair->code, page_size_)) {
        delete pair;
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    try {
        pages_.push_back(pair);
    } catch (...) {
        delete pair;
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    capacity_ += slot_count;
    return pair;
}

HookChainTrampoline::Slot HookChainTrampoline::Allocate() noexcept {
    std::scoped_lock lock(mutex_);
    if (page_size_ == 0) {
        SYSTEM_INFO system_info{};
        GetSystemInfo(&system_info);
        page_size_ = static_cast<std::size_t>(system_info.dwPageSize);
    }
    for (PagePair* pair : pages_) {
        if (pair->next_slot >= pair->slot_count) continue;
        const std::size_t index = pair->next_slot++;
        ++allocated_;
        return {
            pair->code + index * kSlotSize,
            reinterpret_cast<std::atomic<void*>*>(pair->data + index * kSlotSize),
            static_cast<std::uint32_t>(index),
        };
    }
    PagePair* pair = AddPagePair();
    if (pair == nullptr) return {};
    const std::size_t index = pair->next_slot++;
    ++allocated_;
    return {
        pair->code + index * kSlotSize,
        reinterpret_cast<std::atomic<void*>*>(pair->data + index * kSlotSize),
        static_cast<std::uint32_t>(index),
    };
}

bool HookChainTrampoline::IsValid() const noexcept {
    std::scoped_lock lock(mutex_);
    return page_size_ != 0 && !pages_.empty();
}

std::size_t HookChainTrampoline::PageSize() const noexcept {
    std::scoped_lock lock(mutex_);
    return page_size_;
}

std::size_t HookChainTrampoline::Capacity() const noexcept {
    std::scoped_lock lock(mutex_);
    return capacity_;
}

std::size_t HookChainTrampoline::Allocated() const noexcept {
    std::scoped_lock lock(mutex_);
    return allocated_;
}

}  // namespace cabbird
