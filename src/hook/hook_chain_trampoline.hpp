#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace cabbird {

// Process-lifetime x64 indirect jump stubs. Each slot consists of an RX
// `jmp qword ptr [rip + disp32]` and an adjacent RW atomic target pointer.
// The backing pages are intentionally never released because callers may be
// executing a stub while a hook chain is being detached.
class HookChainTrampoline final {
public:
    struct Slot final {
        void* code{};
        std::atomic<void*>* target{};
        std::uint32_t index{};

        [[nodiscard]] explicit operator bool() const noexcept {
            return code != nullptr && target != nullptr;
        }
    };

    HookChainTrampoline() noexcept = default;
    ~HookChainTrampoline();

    HookChainTrampoline(const HookChainTrampoline&) = delete;
    HookChainTrampoline& operator=(const HookChainTrampoline&) = delete;

    [[nodiscard]] Slot Allocate() noexcept;
    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] std::size_t PageSize() const noexcept;
    [[nodiscard]] std::size_t Capacity() const noexcept;
    [[nodiscard]] std::size_t Allocated() const noexcept;

private:
    struct PagePair;

    [[nodiscard]] PagePair* AddPagePair() noexcept;

    mutable std::mutex mutex_;
    std::vector<PagePair*> pages_;
    std::size_t page_size_{};
    std::size_t capacity_{};
    std::size_t allocated_{};
};

}  // namespace cabbird
