#include "cabbird/hook_manager.hpp"
#include "hook_chain_trampoline.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <future>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Call = std::uint64_t (*)(std::uint64_t, double, std::uint64_t, std::uint64_t,
                               void*, double, float, std::uint64_t);

constexpr auto kWaitLimit = std::chrono::seconds(5);
constexpr std::array<std::uint8_t, 8> kNativeEvidence{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83,
};

struct Arguments final {
    std::uint64_t first{};
    double second{};
    std::uint64_t third{};
    std::uint64_t fourth{};
    void* pointer{};
    double sixth{};
    float seventh{};
    std::uint64_t eighth{};
};

const Arguments kArguments{
    0x1122334455667788ULL,
    19.125,
    0x8877665544332211ULL,
    0xfedcba9876543210ULL,
    reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x12345678U)),
    -0.03125,
    7.75F,
    0x0f1e2d3c4b5a6978ULL,
};

std::atomic<Call> g_entry{};
std::atomic<Call> g_second_entry{};
std::atomic<std::uint64_t> g_original_calls{};
std::atomic<std::uint64_t> g_invocations{};
std::atomic<std::uint64_t> g_a_calls{};
std::atomic<std::uint64_t> g_b_calls{};
std::atomic<std::uint64_t> g_c_calls{};
std::atomic<std::uint64_t> g_invocation_failures{};
std::atomic<bool> g_capture_order{};
std::mutex g_order_mutex;
std::vector<char> g_order;
std::mutex g_gate_mutex;
std::condition_variable g_gate_cv;
bool g_b_entered{};
bool g_release_b{};
std::atomic<bool> g_block_b{};
cabbird::HookManager* g_manager{};
void* g_identity{};
std::atomic<std::uintptr_t> g_a_original{};
std::atomic<std::uintptr_t> g_b_original{};
std::atomic<std::uintptr_t> g_c_original{};

[[noreturn]] void Fail(std::string_view message) {
    throw std::runtime_error(std::string(message));
}

void Require(bool condition, std::string_view message) {
    if (!condition) Fail(message);
}

void* ToVoid(Call function) noexcept {
    return reinterpret_cast<void*>(function);
}

Call ToCall(void* pointer) noexcept {
    return reinterpret_cast<Call>(pointer);
}

void Record(char owner) {
    if (!g_capture_order.load(std::memory_order_relaxed)) return;
    std::scoped_lock lock(g_order_mutex);
    g_order.push_back(owner);
}

std::uint64_t ResultFor(const Arguments& args) noexcept {
    return args.first ^ std::rotl(std::bit_cast<std::uint64_t>(args.second), 7) ^
        std::rotl(args.third, 13) ^ std::rotl(args.fourth, 29) ^
        reinterpret_cast<std::uintptr_t>(args.pointer) ^
        std::rotl(std::bit_cast<std::uint64_t>(args.sixth), 19) ^
        std::rotl(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(args.seventh)), 37) ^
        args.eighth;
}

std::uint64_t Target(std::uint64_t first, double second, std::uint64_t third,
                     std::uint64_t fourth, void* pointer, double sixth, float seventh,
                     std::uint64_t eighth) {
    g_original_calls.fetch_add(1, std::memory_order_relaxed);
    return ResultFor({first, second, third, fourth, pointer, sixth, seventh, eighth});
}

std::uint64_t SecondTarget(std::uint64_t first, double second, std::uint64_t third,
                           std::uint64_t fourth, void* pointer, double sixth, float seventh,
                           std::uint64_t eighth) {
    return ResultFor({first, second, third, fourth, pointer, sixth, seventh, eighth}) + 1;
}

cabbird::PluginScope::CallbackLease Acquire(std::string_view owner, std::uint64_t generation) {
    return g_manager->AcquireCallback(owner, generation, g_identity);
}

std::uint64_t HookA(std::uint64_t first, double second, std::uint64_t third,
                    std::uint64_t fourth, void* pointer, double sixth, float seventh,
                    std::uint64_t eighth) {
    auto lease = Acquire("A", 1);
    if (lease) {
        g_a_calls.fetch_add(1, std::memory_order_relaxed);
        Record('A');
    }
    const auto original = reinterpret_cast<Call>(g_a_original.load(std::memory_order_acquire));
    return original(first, second, third, fourth, pointer, sixth, seventh, eighth);
}

std::uint64_t HookB(std::uint64_t first, double second, std::uint64_t third,
                    std::uint64_t fourth, void* pointer, double sixth, float seventh,
                    std::uint64_t eighth) {
    auto lease = Acquire("B", 1);
    if (lease) {
        g_b_calls.fetch_add(1, std::memory_order_relaxed);
        Record('B');
        if (g_block_b.load(std::memory_order_acquire)) {
            std::unique_lock lock(g_gate_mutex);
            g_b_entered = true;
            g_gate_cv.notify_all();
            if (!g_gate_cv.wait_for(lock, kWaitLimit, [] { return g_release_b; })) {
                g_invocation_failures.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const auto original = reinterpret_cast<Call>(g_b_original.load(std::memory_order_acquire));
    return original(first, second, third, fourth, pointer, sixth, seventh, eighth);
}

std::uint64_t HookC(std::uint64_t first, double second, std::uint64_t third,
                    std::uint64_t fourth, void* pointer, double sixth, float seventh,
                    std::uint64_t eighth) {
    auto lease = Acquire("C", 1);
    if (lease) {
        g_c_calls.fetch_add(1, std::memory_order_relaxed);
        Record('C');
    }
    const auto original = reinterpret_cast<Call>(g_c_original.load(std::memory_order_acquire));
    return original(first, second, third, fourth, pointer, sixth, seventh, eighth);
}

struct BackendState final {
    std::atomic<std::uint32_t> initialize_calls{};
    std::atomic<std::uint32_t> uninitialize_calls{};
    std::atomic<std::uint32_t> create_calls{};
    std::atomic<std::uint32_t> enable_calls{};
    std::atomic<std::uint32_t> disable_calls{};
    std::atomic<std::uint32_t> remove_calls{};
    std::atomic<std::uint32_t> queue_enable_calls{};
    std::atomic<std::uint32_t> queue_disable_calls{};
    std::atomic<std::uint32_t> apply_queued_calls{};
    std::array<std::uint8_t, kNativeEvidence.size()> entry_bytes = kNativeEvidence;
    bool reject_disable{};
    bool fail_apply_after_first{};
};

class MockBackend final : public cabbird::HookBackend {
public:
    explicit MockBackend(std::shared_ptr<BackendState> state)
        : state_(std::move(state)), slots_{{
              {ToVoid(&Target), &Target, g_entry}, {state_->entry_bytes.data(), &SecondTarget, g_second_entry},
          }} {}

    bool Initialize() noexcept override {
        state_->initialize_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void Uninitialize() noexcept override {
        state_->uninitialize_calls.fetch_add(1, std::memory_order_relaxed);
    }
    bool Create(void* target, void* detour, void** original) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot || !original) return false;
        slot->ingress = ToCall(detour);
        *original = ToVoid(slot->original);
        state_->create_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Enable(void* target) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot) return false;
        if (target == state_->entry_bytes.data()) {
            constexpr std::array<std::uint8_t, 5> patched_prefix{0xe9, 0x11, 0x22, 0x33, 0x44};
            std::copy(patched_prefix.begin(), patched_prefix.end(), state_->entry_bytes.begin());
        }
        slot->entry.store(slot->ingress, std::memory_order_release);
        state_->enable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Disable(void* target) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot || state_->reject_disable) return false;
        if (target == state_->entry_bytes.data()) {
            std::copy_n(kNativeEvidence.begin(), 5, state_->entry_bytes.begin());
        }
        slot->entry.store(slot->original, std::memory_order_release);
        state_->disable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Remove(void* target) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot) return false;
        slot->entry.store(slot->original, std::memory_order_release);
        state_->remove_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool QueueEnable(void* target) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot) return false;
        slot->pending_entry = slot->ingress;
        state_->queue_enable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool QueueDisable(void* target) noexcept override {
        auto* slot = FindSlot(target);
        if (!slot || state_->reject_disable) return false;
        slot->pending_entry = slot->original;
        state_->queue_disable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool ApplyQueued() noexcept override {
        state_->apply_queued_calls.fetch_add(1, std::memory_order_relaxed);
        bool applied_one = false;
        for (auto& slot : slots_) {
            const Call pending = slot.pending_entry;
            if (!pending) continue;
            if (applied_one && std::exchange(state_->fail_apply_after_first, false)) return false;
            const bool changed = pending == slot.original ? Disable(slot.identity) : Enable(slot.identity);
            if (!changed) return false;
            slot.pending_entry = nullptr;
            applied_one = true;
        }
        return true;
    }

private:
    struct Slot {
        void* identity;
        Call original;
        std::atomic<Call>& entry;
        Call ingress{};
        Call pending_entry{};
    };

    Slot* FindSlot(void* target) noexcept {
        for (auto& slot : slots_) {
            if (slot.identity == target) return &slot;
        }
        return nullptr;
    }

    std::shared_ptr<BackendState> state_;
    std::array<Slot, 2> slots_;
};

void ResetObservations() {
    g_original_calls.store(0, std::memory_order_relaxed);
    g_invocations.store(0, std::memory_order_relaxed);
    g_a_calls.store(0, std::memory_order_relaxed);
    g_b_calls.store(0, std::memory_order_relaxed);
    g_c_calls.store(0, std::memory_order_relaxed);
    g_invocation_failures.store(0, std::memory_order_relaxed);
    std::scoped_lock lock(g_order_mutex);
    g_order.clear();
}

std::uint64_t Invoke() {
    const Call entry = g_entry.load(std::memory_order_acquire);
    if (entry == nullptr) Fail("mock backend entry is not installed");
    g_invocations.fetch_add(1, std::memory_order_relaxed);
    return entry(kArguments.first, kArguments.second, kArguments.third, kArguments.fourth,
                 kArguments.pointer, kArguments.sixth, kArguments.seventh, kArguments.eighth);
}

void Attach(cabbird::HookManager& manager, const char* owner, Call detour,
            std::atomic<std::uintptr_t>& original) {
    void* output{};
    Require(manager.Create(owner, 1, "chain test", ToVoid(&Target), ToVoid(detour), &output),
            "HookManager::Create rejected a distinct chain node");
    Require(output != nullptr, "HookManager did not return a per-node passthrough");
    original.store(reinterpret_cast<std::uintptr_t>(output), std::memory_order_release);
    Require(manager.EnableOwner(owner, 1), "HookManager::EnableOwner failed");
}

void ExpectOrder(std::initializer_list<char> expected) {
    std::scoped_lock lock(g_order_mutex);
    Require(std::vector<char>(expected) == g_order, "detour order did not match the chain order");
}

void TestTrampoline() {
    cabbird::HookChainTrampoline trampoline;
    const auto slot = trampoline.Allocate();
    Require(static_cast<bool>(slot), "trampoline allocation failed");
    Require(trampoline.PageSize() == 4096, "Windows x64 page size was not 4 KiB");
    Require(trampoline.Capacity() == 512, "one code page did not expose 512 slots");
    Require(trampoline.Allocated() == 1, "trampoline allocation count is incorrect");
    Require(slot.target->is_lock_free(), "pointer slot is not lock free on x64");
    Require(reinterpret_cast<std::uintptr_t>(slot.target) % alignof(std::atomic<void*>) == 0,
            "pointer slot is not correctly aligned");

    MEMORY_BASIC_INFORMATION code_info{};
    MEMORY_BASIC_INFORMATION data_info{};
    Require(VirtualQuery(slot.code, &code_info, sizeof(code_info)) != 0, "code page query failed");
    Require(VirtualQuery(slot.target, &data_info, sizeof(data_info)) != 0, "data page query failed");
    Require(code_info.Protect == PAGE_EXECUTE_READ, "trampoline code page is not RX");
    Require(data_info.Protect == PAGE_READWRITE, "trampoline pointer page is not RW");
    const auto* bytes = static_cast<const std::uint8_t*>(slot.code);
    Require(bytes[0] == 0xffU && bytes[1] == 0x25U, "slot is not an indirect RIP jump");

    slot.target->store(ToVoid(&Target), std::memory_order_release);
    const auto trampoline_call = ToCall(slot.code);
    Require(trampoline_call(kArguments.first, kArguments.second, kArguments.third, kArguments.fourth,
                            kArguments.pointer, kArguments.sixth, kArguments.seventh,
                            kArguments.eighth) == ResultFor(kArguments),
            "x64 trampoline changed the function arguments or result");
}

void TestAotChain() {
    ResetObservations();
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    g_manager = &manager;
    g_identity = ToVoid(&Target);
    g_entry.store(&Target, std::memory_order_release);
    g_capture_order.store(true, std::memory_order_release);

    Attach(manager, "A", &HookA, g_a_original);
    Attach(manager, "B", &HookB, g_b_original);
    const auto expected = Invoke();
    Require(expected == ResultFor(kArguments), "A/B chain changed the return value");
    ExpectOrder({'B', 'A'});
    Require(state->create_calls.load() == 1, "shared target installed more than one backend hook");
    Require(g_original_calls.load() == 1, "original target did not run exactly once");

    void* duplicate_original{};
    Require(!manager.Create("A", 1, "duplicate", ToVoid(&Target), ToVoid(&HookA),
                            &duplicate_original),
            "duplicate owner/generation registration was accepted");

    g_order.clear();
    Require(manager.Remove("B", 1, g_identity, std::chrono::milliseconds(5000)),
            "removing the chain head failed");
    static_cast<void>(Invoke());
    ExpectOrder({'A'});
    Attach(manager, "B", &HookB, g_b_original);
    g_order.clear();
    Require(manager.Remove("A", 1, g_identity, std::chrono::milliseconds(5000)),
            "removing the chain tail failed");
    static_cast<void>(Invoke());
    ExpectOrder({'B'});
    Require(manager.Remove("B", 1, g_identity, std::chrono::milliseconds(5000)),
            "removing the final chain node failed");
    Require(Invoke() == ResultFor(kArguments), "empty chain did not restore the original target");
    Require(state->create_calls.load() == 1, "AOT chain created more than one underlying hook");
    Require(state->disable_calls.load() == 1 && state->remove_calls.load() == 1,
            "final node removal did not disable and remove the sole underlying hook");
    Require(g_original_calls.load() == 4, "a chain call skipped or repeated the original target");

    g_capture_order.store(false, std::memory_order_release);
    g_manager = nullptr;
}

void TestMiddleRemovalAndDrain() {
    ResetObservations();
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    g_manager = &manager;
    g_identity = ToVoid(&Target);
    g_entry.store(&Target, std::memory_order_release);
    g_capture_order.store(true, std::memory_order_release);
    Attach(manager, "A", &HookA, g_a_original);
    Attach(manager, "B", &HookB, g_b_original);
    Attach(manager, "C", &HookC, g_c_original);

    static_cast<void>(Invoke());
    ExpectOrder({'C', 'B', 'A'});
    g_order.clear();

    std::packaged_task<std::uint64_t()> blocked_call(Invoke);
    auto blocked_result = blocked_call.get_future();
    {
        std::jthread in_flight;
        struct BlockCallback final {
            BlockCallback() {
                std::scoped_lock lock(g_gate_mutex);
                g_b_entered = false;
                g_release_b = false;
                g_block_b.store(true, std::memory_order_release);
            }
            ~BlockCallback() {
                {
                    std::scoped_lock lock(g_gate_mutex);
                    g_release_b = true;
                }
                g_gate_cv.notify_all();
                g_block_b.store(false, std::memory_order_release);
            }
        } gate;
        in_flight = std::jthread(std::move(blocked_call));
        {
            std::unique_lock lock(g_gate_mutex);
            Require(g_gate_cv.wait_for(lock, kWaitLimit, [] { return g_b_entered; }),
                    "the B callback did not reach the drain gate");
        }
        Require(!manager.Remove("B", 1, g_identity, std::chrono::milliseconds(10)),
                "removal succeeded before the B callback lease drained");
    }
    Require(g_invocation_failures.load() == 0, "the B callback timed out at the drain gate");
    Require(blocked_result.get() == ResultFor(kArguments), "the drained call lost its result");
    Require(manager.Remove("B", 1, g_identity, std::chrono::milliseconds(5000)),
            "middle node removal did not finish after its lease drained");

    g_order.clear();
    static_cast<void>(Invoke());
    ExpectOrder({'C', 'A'});
    Require(manager.RemoveOwner("C", 1, std::chrono::milliseconds(5000)),
            "RemoveOwner failed for a chain node");
    g_order.clear();
    static_cast<void>(Invoke());
    ExpectOrder({'A'});
    Require(manager.RemoveOwner("A", 1, std::chrono::milliseconds(5000)),
            "RemoveOwner failed for the final chain node");
    Require(Invoke() == ResultFor(kArguments), "RemoveOwner did not restore the original target");
    Require(state->create_calls.load() == 1 && state->remove_calls.load() == 1,
            "middle removal disturbed the single underlying hook");

    g_capture_order.store(false, std::memory_order_release);
    g_manager = nullptr;
}

class MockManagedOperations final : public cabbird::HookOperations {
public:
    explicit MockManagedOperations(Call original = &Target) : original_(original) {}

    bool Create(void* ingress, void** original) noexcept override {
        if (ingress == nullptr || original == nullptr) return false;
        ingress_ = ToCall(ingress);
        *original = ToVoid(original_);
        create_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Enable() noexcept override {
        g_entry.store(ingress_, std::memory_order_release);
        enable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Disable() noexcept override {
        g_entry.store(original_, std::memory_order_release);
        disable_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Remove() noexcept override {
        g_entry.store(original_, std::memory_order_release);
        remove_calls.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool Refresh() noexcept override {
        refresh_calls.fetch_add(1, std::memory_order_relaxed);
        return refresh_succeeds;
    }

    std::atomic<std::uint32_t> create_calls{};
    std::atomic<std::uint32_t> enable_calls{};
    std::atomic<std::uint32_t> disable_calls{};
    std::atomic<std::uint32_t> remove_calls{};
    std::atomic<std::uint32_t> refresh_calls{};
    bool refresh_succeeds{true};

private:
    Call original_;
    Call ingress_{};
};

void TestManagedChain() {
    ResetObservations();
    int identity_token{};
    g_identity = &identity_token;
    g_entry.store(&Target, std::memory_order_release);
    g_capture_order.store(true, std::memory_order_release);
    auto first_operations = std::make_shared<MockManagedOperations>();
    auto second_operations = std::make_shared<MockManagedOperations>();
    cabbird::HookManager manager(std::unique_ptr<cabbird::HookBackend>{});
    g_manager = &manager;

    void* first_original{};
    Require(manager.CreateManaged("A", 1, "managed A", g_identity, ToVoid(&HookA),
                                  &first_original, first_operations, ToVoid(&Target)),
            "first managed chain node was rejected");
    Require(first_original != nullptr, "first managed node did not get a passthrough");
    g_a_original.store(reinterpret_cast<std::uintptr_t>(first_original), std::memory_order_release);
    Require(manager.EnableOwner("A", 1), "first managed hook did not enable");
    Require(first_operations->create_calls.load() == 1,
            "managed source did not create its single ingress hook");

    void* second_original{};
    Require(manager.CreateManaged("B", 1, "managed B", g_identity, ToVoid(&HookB),
                                  &second_original, second_operations, ToVoid(&Target)),
            "second managed chain node was rejected");
    Require(second_original != nullptr, "second managed node did not get a passthrough");
    g_b_original.store(reinterpret_cast<std::uintptr_t>(second_original), std::memory_order_release);
    Require(manager.EnableOwner("B", 1), "second managed hook did not enable");
    Require(manager.Refresh("A", 1, g_identity),
            "first managed node lost refresh after a second node joined");
    Require(manager.Refresh("B", 1, g_identity),
            "second managed node did not refresh through the shared source");
    static_cast<void>(Invoke());
    ExpectOrder({'B', 'A'});

    Require(manager.Remove("B", 1, g_identity, std::chrono::milliseconds(5000)),
            "removing the second managed node failed");
    Require(manager.Refresh("A", 1, g_identity),
            "first managed node lost refresh after second node removal");
    Require(first_operations->disable_calls.load() == 0 && first_operations->remove_calls.load() == 0,
            "removing one managed node disabled or removed the shared source");
    Require(second_operations->create_calls.load() == 0 && second_operations->enable_calls.load() == 0 &&
                second_operations->disable_calls.load() == 0 && second_operations->remove_calls.load() == 0,
            "second subscriber operated on a duplicate managed source");
    g_order.clear();
    static_cast<void>(Invoke());
    ExpectOrder({'A'});

    Require(manager.Remove("A", 1, g_identity, std::chrono::milliseconds(5000)),
            "removing the last managed node failed");
    Require(first_operations->disable_calls.load() == 1 && first_operations->remove_calls.load() == 1,
            "last managed node did not disable and remove its shared source");
    Require(first_operations->enable_calls.load() == 1,
            "adding a second managed node enabled the source more than once");
    Require(g_entry.load(std::memory_order_acquire) == &Target,
            "last managed removal did not restore the original slot pointer");
    Require(Invoke() == ResultFor(kArguments), "managed removal did not restore original dispatch");
    g_capture_order.store(false, std::memory_order_release);
    g_manager = nullptr;
}

void TestManagedJoinRejectionAndOwnerDisable() {
    int identity_token{};
    void* const identity = &identity_token;
    g_entry.store(&Target, std::memory_order_release);
    auto installed = std::make_shared<MockManagedOperations>();
    auto changed = std::make_shared<MockManagedOperations>(&SecondTarget);
    auto candidate = std::make_shared<MockManagedOperations>();
    cabbird::HookManager manager(std::unique_ptr<cabbird::HookBackend>{});

    void* original{};
    Require(manager.CreateManaged("A", 1, "managed A", identity, ToVoid(&HookA), &original,
                                  installed, ToVoid(&Target)),
            "first managed registration failed");
    Require(manager.EnableOwner("A", 1), "managed source did not enable");
    Require(g_entry.load(std::memory_order_acquire) != &Target,
            "managed enable did not install its dispatch slot");

    bool source_unavailable{};
    void* rejected_original{};
    Require(!manager.CreateManaged("B", 1, "changed entry", identity, ToVoid(&HookB),
                                   &rejected_original, changed, ToVoid(&SecondTarget), &source_unavailable) &&
                source_unavailable,
            "managed node joined a chain with a different original entry");
    installed->refresh_succeeds = false;
    const auto refreshes = installed->refresh_calls.load();
    source_unavailable = false;
    Require(!manager.CreateManaged("B", 1, "unhealthy source", identity, ToVoid(&HookB),
                                   &rejected_original, candidate, ToVoid(&Target), &source_unavailable) &&
                source_unavailable,
            "managed node joined a chain after its source failed Refresh");
    Require(installed->refresh_calls.load() > refreshes && manager.Snapshot().size() == 1,
            "managed join did not validate its shared source before adding an owner record");
    Require(changed->create_calls.load() == 0 && candidate->create_calls.load() == 0,
            "managed join installed a candidate source after rejection");

    Require(manager.DisableOwner("A", 1), "managed owner disable failed");
    Require(installed->disable_calls.load() == 1 && g_entry.load(std::memory_order_acquire) == &Target,
            "disable of the last active managed node did not restore its dispatch slot");
    Require(manager.RemoveOwner("A", 1, kWaitLimit), "disabled managed owner removal failed");
    Require(installed->disable_calls.load() == 1 && installed->remove_calls.load() == 1 &&
                g_entry.load(std::memory_order_acquire) == &Target,
            "removing a disabled managed owner disturbed the restored dispatch slot");
}

void TestAotOwnerBatch() {
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    g_entry.store(&Target, std::memory_order_release);
    g_second_entry.store(&SecondTarget, std::memory_order_release);
    void* const second_target = state->entry_bytes.data();
    void* first_original{};
    void* second_original{};
    Require(manager.Create("A", 1, "first AOT", ToVoid(&Target), ToVoid(&HookA), &first_original) &&
                manager.Create("A", 1, "second AOT", second_target, ToVoid(&HookA), &second_original),
            "owner registration across two AOT targets failed");
    Require(manager.EnableOwner("A", 1), "AOT owner enable failed");
    Require(state->queue_enable_calls.load() == 2 && state->apply_queued_calls.load() == 1 &&
                state->enable_calls.load() == 2,
            "owner enable did not batch both AOT targets into one apply");
    Attach(manager, "B", &HookB, g_b_original);
    Require(manager.DisableOwner("B", 1), "disable of the shared AOT owner failed");
    Require(state->queue_enable_calls.load() == 2 && state->queue_disable_calls.load() == 0 &&
                state->apply_queued_calls.load() == 1 && state->disable_calls.load() == 0,
            "shared AOT source changed physical state with another node still active");
    Require(manager.DisableOwner("A", 1), "AOT owner disable failed");
    Require(state->queue_disable_calls.load() == 2 && state->apply_queued_calls.load() == 2 &&
                state->disable_calls.load() == 2,
            "last active AOT nodes did not batch the physical disable");
    Require(g_entry.load(std::memory_order_acquire) == &Target &&
                g_second_entry.load(std::memory_order_acquire) == &SecondTarget,
            "disabling the AOT owner did not restore both targets");
}

void TestAotOwnerBatchRollback() {
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    g_entry.store(&Target, std::memory_order_release);
    g_second_entry.store(&SecondTarget, std::memory_order_release);
    void* first_original{};
    void* second_original{};
    Require(manager.Create("A", 1, "first AOT", ToVoid(&Target), ToVoid(&HookA), &first_original) &&
                manager.Create("A", 1, "second AOT", state->entry_bytes.data(), ToVoid(&HookA), &second_original),
            "owner registration for partial AOT batch failed");

    state->fail_apply_after_first = true;
    Require(!manager.EnableOwner("A", 1), "owner enable hid a partial batch failure");
    Require(state->enable_calls.load() == 1 && state->apply_queued_calls.load() == 2,
            "owner enable did not roll back the partly applied batch");
    Require(g_entry.load(std::memory_order_acquire) == &Target &&
                g_second_entry.load(std::memory_order_acquire) == &SecondTarget,
            "partial owner enable did not restore both original slots");

    Require(manager.EnableOwner("A", 1), "owner could not enable after batch rollback");
    Require(g_entry.load(std::memory_order_acquire) != &Target &&
                g_second_entry.load(std::memory_order_acquire) != &SecondTarget,
            "owner enable retry did not install both slots");
    Require(manager.DisableOwner("A", 1), "owner could not disable after batch rollback");
    Require(g_entry.load(std::memory_order_acquire) == &Target &&
                g_second_entry.load(std::memory_order_acquire) == &SecondTarget,
            "owner disable did not restore both slots after retry");
}

void TestAotEvidenceAfterPatch() {
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    void* const target = state->entry_bytes.data();
    Require(manager.MatchesNativeOriginal(target, kNativeEvidence),
            "AOT evidence did not match before installation");
    void* first_original{};
    Require(manager.Create("A", 1, "first AOT", target, ToVoid(&HookA), &first_original) &&
                manager.EnableOwner("A", 1),
            "first evidenced AOT node did not enable");
    Require(state->entry_bytes.front() == 0xe9U &&
                manager.MatchesNativeOriginal(target, kNativeEvidence),
            "AOT evidence did not match the original bytes after the entry jump was installed");
    auto wrong_evidence = kNativeEvidence;
    wrong_evidence.front() = 0x90;
    Require(!manager.MatchesNativeOriginal(target, wrong_evidence),
            "AOT evidence with the wrong original prefix was accepted");
    state->entry_bytes.back() = 0x90;
    Require(!manager.MatchesNativeOriginal(target, kNativeEvidence),
            "AOT evidence ignored changes after the entry jump");
    state->entry_bytes.back() = kNativeEvidence.back();
    void* second_original{};
    Require(manager.MatchesNativeOriginal(target, kNativeEvidence) &&
                manager.Create("B", 1, "second AOT", target, ToVoid(&HookB), &second_original) &&
                manager.EnableOwner("B", 1) && state->create_calls.load() == 1,
            "the second evidenced node did not share the existing AOT source");
}

void TestFinalAotRemovalFailure() {
    auto state = std::make_shared<BackendState>();
    {
        cabbird::HookManager manager(std::make_unique<MockBackend>(state));
        void* const target = ToVoid(&Target);
        g_entry.store(&Target, std::memory_order_release);
        Attach(manager, "A", &HookA, g_a_original);
        {
            auto lease = manager.AcquireCallback("A", 1, target);
            Require(static_cast<bool>(lease), "test did not acquire the final AOT node lease");
            Require(!manager.Remove("A", 1, target, std::chrono::milliseconds(10)),
                    "final AOT removal succeeded before its callback lease drained");
            Require(state->remove_calls.load() == 0 && manager.Snapshot().size() == 1,
                    "timed-out removal discarded the final AOT source or its record");
        }
        Require(manager.Remove("A", 1, target, kWaitLimit),
                "final AOT removal did not succeed after its callback lease drained");

        Attach(manager, "A", &HookA, g_a_original);
        state->reject_disable = true;
        Require(!manager.DisableOwner("A", 1), "owner disable did not propagate a queue failure");
        Require(!manager.Remove("A", 1, target, kWaitLimit),
                "final AOT removal succeeded after physical disable failed");
        Require(state->remove_calls.load() == 1 && manager.Snapshot().size() == 1,
                "failed disable discarded the final AOT source or its record");
    }
    Require(state->uninitialize_calls.load() == 0 && state->remove_calls.load() == 1,
            "destruction released the backend after final AOT removal failed");
}

void TestConcurrentInsertRemove() {
    ResetObservations();
    auto state = std::make_shared<BackendState>();
    cabbird::HookManager manager(std::make_unique<MockBackend>(state));
    g_manager = &manager;
    g_identity = ToVoid(&Target);
    g_entry.store(&Target, std::memory_order_release);
    Attach(manager, "A", &HookA, g_a_original);
    Attach(manager, "B", &HookB, g_b_original);

    std::packaged_task<std::uint64_t()> first_call(Invoke);
    auto started = first_call.get_future();
    std::packaged_task<std::uint32_t(std::stop_token)> exercise_calls([&](std::stop_token stop) {
        first_call();
        const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
        std::uint32_t calls = 0;
        do {
            if (Invoke() != ResultFor(kArguments)) {
                g_invocation_failures.fetch_add(1, std::memory_order_relaxed);
            }
            ++calls;
        } while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline);
        return calls;
    });
    auto completed_calls = exercise_calls.get_future();
    std::jthread caller(std::move(exercise_calls));
    Require(started.wait_for(kWaitLimit) == std::future_status::ready,
            "stress caller did not complete an invocation before chain updates");
    Require(started.get() == ResultFor(kArguments), "first stress call lost its result");
    for (std::uint32_t iteration = 0; iteration < 300; ++iteration) {
        if (!manager.Remove("B", 1, g_identity, std::chrono::milliseconds(5000))) {
            Fail("concurrent B removal failed");
        }
        Attach(manager, "B", &HookB, g_b_original);
    }
    caller.request_stop();
    caller.join();
    Require(completed_calls.get() > 0U && g_b_calls.load() > 0U,
            "stress caller did not exercise the shared chain");
    Require(g_invocation_failures.load() == 0, "concurrent insert/remove lost a return value");
    Require(g_original_calls.load() == g_invocations.load(),
            "concurrent insert/remove lost or repeated an original call");
    Require(manager.RemoveOwner("B", 1, kWaitLimit), "stress test did not remove its updated owner");
    Require(manager.RemoveOwner("A", 1, std::chrono::milliseconds(5000)),
            "stress test did not remove the persistent owner");
    Require(state->create_calls.load() == 1 && state->remove_calls.load() == 1,
            "stress insertion installed or removed multiple underlying hooks");
    g_manager = nullptr;
}

}  // namespace

int main() {
    try {
        TestTrampoline();
        TestAotChain();
        TestMiddleRemovalAndDrain();
        TestManagedChain();
        TestManagedJoinRejectionAndOwnerDisable();
        TestAotOwnerBatch();
        TestAotOwnerBatchRollback();
        TestAotEvidenceAfterPatch();
        TestFinalAotRemovalFailure();
        TestConcurrentInsertRemove();
        std::cout << "cabbird_hook_chain_tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "cabbird_hook_chain_tests failed: " << error.what() << '\n';
        return 1;
    }
}
