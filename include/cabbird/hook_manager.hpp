#pragma once

#include "cabbird/plugin_scope.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cabbird {

class HookChainTrampoline;

class HookBackend {
public:
    virtual ~HookBackend() = default;
    virtual bool Initialize() noexcept = 0;
    virtual void Uninitialize() noexcept = 0;
    virtual bool Create(void* target, void* detour, void** original) noexcept = 0;
    virtual bool Enable(void* target) noexcept = 0;
    virtual bool Disable(void* target) noexcept = 0;
    virtual bool Remove(void* target) noexcept = 0;
    // Batch operations: Queue* defers the work and ApplyQueued performs all of
    // it under a single thread suspension. The default performs each operation
    // immediately, so a backend without batching keeps the same semantics with
    // one suspension per call.
    virtual bool QueueEnable(void* target) noexcept { return Enable(target); }
    virtual bool QueueDisable(void* target) noexcept { return Disable(target); }
    virtual bool ApplyQueued() noexcept { return true; }
};

// Host-owned non-code hook source (for example verified Unity dispatch slots).
// Operations never invoke plugin code and keep their source alive until Remove.
class HookOperations {
public:
    virtual ~HookOperations() = default;
    virtual bool Create(void* ingress, void** original) noexcept = 0;
    virtual bool Enable() noexcept = 0;
    virtual bool Disable() noexcept = 0;
    virtual bool Remove() noexcept = 0;
    virtual bool Refresh() noexcept = 0;
};

[[nodiscard]] std::unique_ptr<HookBackend> CreateMinHookBackend();

struct HookRecordView {
    std::string owner;
    std::uint64_t generation{};
    std::string label;
    void* target{};
    bool enabled{};
};

class HookManager final {
public:
    HookManager(
        std::unique_ptr<HookBackend> backend,
        std::shared_ptr<ResourceLedger> ledger = std::make_shared<ResourceLedger>());
    ~HookManager();

    HookManager(const HookManager&) = delete;
    HookManager& operator=(const HookManager&) = delete;

    bool Create(
        std::string owner, std::uint64_t generation, std::string label,
        void* target, void* detour, void** original);
    bool CreateManaged(std::string owner, std::uint64_t generation, std::string label,
                       void* identity, void* detour, void** original,
                       std::shared_ptr<HookOperations> operations, void* expected_original,
                       bool* source_unavailable = nullptr);
    // Use the saved entry bytes while this manager owns the native patch.
    [[nodiscard]] bool MatchesNativeOriginal(
        void* target, std::span<const std::uint8_t> expected) const;
    [[nodiscard]] bool Contains(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    bool Refresh(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    bool Enable(std::string_view owner, std::uint64_t generation, void* target) noexcept;
    bool EnableOwner(std::string_view owner, std::uint64_t generation) noexcept;
    bool DisableOwner(std::string_view owner, std::uint64_t generation) noexcept;
    bool Remove(
        std::string_view owner, std::uint64_t generation, void* target,
        std::chrono::milliseconds callback_timeout = std::chrono::milliseconds(5000)) noexcept;
    bool RemoveOwner(
        std::string_view owner, std::uint64_t generation,
        std::chrono::milliseconds callback_timeout = std::chrono::milliseconds(5000)) noexcept;
    [[nodiscard]] PluginScope::CallbackLease AcquireCallback(
        std::string_view owner, std::uint64_t generation) noexcept;
    [[nodiscard]] PluginScope::CallbackLease AcquireCallback(
        std::string_view owner, std::uint64_t generation, void* target) noexcept;
    [[nodiscard]] std::vector<HookRecordView> Snapshot() const;

private:
    struct HookRecord;
    struct OwnerGroup;
    struct HookChain;
    struct HookNode;
    [[nodiscard]] static std::string GroupKey(std::string_view owner, std::uint64_t generation);
    [[nodiscard]] bool CreateEntry(
        std::string owner, std::uint64_t generation, std::string label,
        void* identity, void* detour, void** original,
        std::shared_ptr<HookOperations> operations, void* expected_original, bool* source_unavailable);
    [[nodiscard]] bool RewireChainLocked(HookChain& chain) noexcept;
    [[nodiscard]] bool DisableGroupLocked(OwnerGroup& group) noexcept;
    [[nodiscard]] bool DisableHooksLocked(std::span<HookRecord* const> hooks) noexcept;
    [[nodiscard]] HookRecord* FindHookLocked(const std::string& key, void* target) noexcept;

    std::unique_ptr<HookBackend> backend_;
    std::unique_ptr<HookChainTrampoline> trampoline_;
    std::shared_ptr<ResourceLedger> ledger_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, OwnerGroup> groups_;
    std::unordered_map<void*, std::shared_ptr<HookChain>> chains_;
    bool initialized_{};
};

}  // namespace cabbird
