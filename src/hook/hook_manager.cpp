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
#include <utility>

namespace cabbird {

struct HookManager::HookNode {
    void* detour{};
    HookChainTrampoline::Slot next_slot;
    bool enabled{};
    bool stopping{};
};

struct HookManager::HookChain {
    // A source can retain physical writes after a partial batch or slot edit.
    enum class SourceState { Disabled, Enabled, Uncertain };

    void* identity{};
    HookChainTrampoline::Slot ingress;
    HookChainTrampoline::Slot original_slot;
    void* underlying_original{};
    // MinHook x64 replaces at most five bytes at the entry (a relative JMP).
    std::array<std::uint8_t, 5> original_prefix{};
    bool has_original_prefix{};
    bool managed{};
    SourceState source_state{SourceState::Disabled};
    std::shared_ptr<HookOperations> operations;
    std::vector<std::unique_ptr<HookNode>> nodes;

    bool Detach(HookNode* node, HookBackend* backend) noexcept {
        if (nodes.size() == 1) {
            if (source_state != SourceState::Disabled) return false;
            if (!managed) {
                // The entry is restored. Route new jumps there before the backend frees its trampoline.
                original_slot.target->store(identity, std::memory_order_release);
                node->next_slot.target->store(identity, std::memory_order_release);
                ingress.target->store(identity, std::memory_order_release);
            }
            if (!(managed ? operations->Remove() : backend->Remove(identity))) {
                if (!managed) {
                    original_slot.target->store(underlying_original, std::memory_order_release);
                    node->next_slot.target->store(underlying_original, std::memory_order_release);
                    ingress.target->store(underlying_original, std::memory_order_release);
                }
                return false;
            }
        } else if (node->next_slot.code != original_slot.code) {
            // The oldest node's passthrough always leads to the original, even after it leaves.
            node->next_slot.target->store(original_slot.code, std::memory_order_release);
        }
        std::erase_if(nodes, [node](const auto& candidate) { return candidate.get() == node; });
        return true;
    }
};

struct HookManager::HookRecord {
    std::string label;
    std::shared_ptr<HookChain> chain;
    HookNode* node{};
    std::uint64_t ledger_token{};
    std::shared_ptr<PluginScope> callback_scope;
};

struct HookManager::OwnerGroup {
    std::string owner;
    std::uint64_t generation{};
    std::shared_ptr<PluginScope> scope;
    std::vector<HookRecord> hooks;
    bool stopping{};
};

HookManager::HookManager(
    std::unique_ptr<HookBackend> backend, std::shared_ptr<ResourceLedger> ledger)
    : backend_(std::move(backend)),
      trampoline_(std::make_unique<HookChainTrampoline>()),
      ledger_(std::move(ledger)) {}

HookManager::~HookManager() {
    std::vector<std::pair<std::string, std::uint64_t>> owners;
    {
        std::scoped_lock lock(mutex_);
        owners.reserve(groups_.size());
        for (const auto& entry : groups_) {
            owners.emplace_back(entry.second.owner, entry.second.generation);
        }
    }
    bool removed_all = true;
    for (const auto& [owner, generation] : owners) {
        if (!RemoveOwner(owner, generation, std::chrono::milliseconds(5000))) removed_all = false;
    }
    std::scoped_lock lock(mutex_);
    // A retained hook or callback can still reach a backend trampoline.
    if (removed_all && initialized_) backend_->Uninitialize();
    initialized_ = false;
}

std::string HookManager::GroupKey(std::string_view owner, std::uint64_t generation) {
    return std::string(owner) + '#' + std::to_string(generation);
}

bool HookManager::Create(
    std::string owner, std::uint64_t generation, std::string label,
    void* target, void* detour, void** original) {
    return CreateEntry(std::move(owner), generation, std::move(label), target, detour, original,
                       {}, nullptr, nullptr);
}

bool HookManager::CreateManaged(
    std::string owner, std::uint64_t generation, std::string label,
    void* identity, void* detour, void** original, std::shared_ptr<HookOperations> operations,
    void* expected_original, bool* source_unavailable) {
    if (source_unavailable) *source_unavailable = false;
    if (!operations || !expected_original) return false;
    return CreateEntry(std::move(owner), generation, std::move(label), identity, detour, original,
                       std::move(operations), expected_original, source_unavailable);
}

bool HookManager::CreateEntry(
    std::string owner, std::uint64_t generation, std::string label,
    void* identity, void* detour, void** original, std::shared_ptr<HookOperations> operations,
    void* expected_original, bool* source_unavailable) {
    if (owner.empty() || !identity || !detour || !original) return false;
    const bool managed = static_cast<bool>(operations);
    if (!managed && !backend_) return false;

    const auto key = GroupKey(owner, generation);
    std::scoped_lock lock(mutex_);
    auto group = groups_.find(key);
    const bool new_group = group == groups_.end();
    if (!new_group && (group->second.stopping || std::any_of(
            group->second.hooks.begin(), group->second.hooks.end(),
            [identity](const HookRecord& hook) { return hook.chain->identity == identity; }))) {
        return false;
    }

    auto chain_entry = chains_.find(identity);
    const bool new_chain = chain_entry == chains_.end();
    *original = nullptr;
    if (!new_chain) {
        const auto& chain = *chain_entry->second;
        if (chain.managed != managed) return false;
        if (managed && (!chain.operations->Refresh() || chain.underlying_original != expected_original)) {
            if (source_unavailable) *source_unavailable = true;
            return false;
        }
    }

    std::shared_ptr<PluginScope> callback_scope;
    std::uint64_t ledger_token{};
    bool hook_added{};
    bool initialized_here{};
    const auto rollback = [&]() noexcept {
        if (ledger_token != 0) static_cast<void>(callback_scope->Release(ledger_token));
        if (hook_added) group->second.hooks.pop_back();
        if (new_group) groups_.erase(key);
        if (new_chain) chains_.erase(identity);
        if (initialized_here) {
            backend_->Uninitialize();
            initialized_ = false;
        }
    };

    try {
        auto node = std::make_unique<HookNode>();
        node->detour = detour;
        node->next_slot = trampoline_->Allocate();
        if (!node->next_slot) return false;

        if (new_chain) {
            auto chain = std::make_shared<HookChain>();
            chain->identity = identity;
            chain->ingress = trampoline_->Allocate();
            if (!chain->ingress) return false;
            chain->original_slot = node->next_slot;
            chain->managed = managed;
            chain->operations = std::move(operations);
            chain_entry = chains_.emplace(identity, std::move(chain)).first;
        }
        if (new_group) {
            group = groups_.emplace(key, OwnerGroup{
                owner, generation, std::make_shared<PluginScope>(ledger_, owner, generation), {}, false}).first;
        }
        callback_scope = std::make_shared<PluginScope>(ledger_, owner, generation);
        ledger_token = callback_scope->Register(PluginResourceKind::Hook, !managed && label.empty() ? "hook" : label);
        if (ledger_token == 0) {
            rollback();
            return false;
        }

        // Finish bookkeeping before creating a hook source so every source has an owner record.
        HookNode* const added_node = node.get();
        const auto& chain = chain_entry->second;
        group->second.hooks.push_back({std::move(label), chain, added_node, ledger_token, callback_scope});
        hook_added = true;
        chain->nodes.push_back(std::move(node));

        if (new_chain) {
            if (!managed && !initialized_) {
                if (!backend_->Initialize()) {
                    rollback();
                    return false;
                }
                initialized_ = true;
                initialized_here = true;
            }
            bool created{};
            if (managed) {
                created = chain->operations->Create(chain->ingress.code, &chain->underlying_original);
            } else {
                SIZE_T bytes_read{};
                chain->has_original_prefix = ReadProcessMemory(
                    GetCurrentProcess(), identity, chain->original_prefix.data(),
                    chain->original_prefix.size(), &bytes_read) && bytes_read == chain->original_prefix.size();
                created = backend_->Create(identity, chain->ingress.code, &chain->underlying_original);
            }
            if (!created) {
                rollback();
                return false;
            }
        }

        static_cast<void>(RewireChainLocked(*chain));
        *original = added_node->next_slot.code;
        return true;
    } catch (...) {
        rollback();
        return false;
    }
}

bool HookManager::RewireChainLocked(HookChain& chain) noexcept {
    // Nodes are stored oldest first. Publish each passthrough before its detour can be reached.
    void* next = chain.underlying_original;
    bool has_active_node{};
    for (const auto& node : chain.nodes) {
        node->next_slot.target->store(next, std::memory_order_release);
        if (node->enabled && !node->stopping) {
            next = node->detour;
            has_active_node = true;
        }
    }
    chain.ingress.target->store(next, std::memory_order_release);
    return has_active_node;
}

HookManager::HookRecord* HookManager::FindHookLocked(
    const std::string& key, void* target) noexcept {
    const auto group = groups_.find(key);
    if (group == groups_.end()) return nullptr;
    auto& hooks = group->second.hooks;
    const auto hook = std::find_if(hooks.begin(), hooks.end(), [target](const HookRecord& candidate) {
        return candidate.chain->identity == target;
    });
    return hook == hooks.end() ? nullptr : &*hook;
}

bool HookManager::MatchesNativeOriginal(void* target, std::span<const std::uint8_t> expected) const {
    std::scoped_lock lock(mutex_);
    const auto found = chains_.find(target);
    const auto* chain = found == chains_.end() ? nullptr : found->second.get();
    if (chain && chain->managed) return false;

    std::vector<std::uint8_t> actual(expected.size());
    std::size_t prefix_size{};
    if (chain && chain->source_state != HookChain::SourceState::Disabled) {
        if (!chain->has_original_prefix) return false;
        prefix_size = std::min(expected.size(), chain->original_prefix.size());
        std::copy_n(chain->original_prefix.begin(), prefix_size, actual.begin());
    }
    const auto suffix_size = expected.size() - prefix_size;
    if (suffix_size != 0) {
        SIZE_T bytes_read{};
        if (!ReadProcessMemory(GetCurrentProcess(), static_cast<const std::uint8_t*>(target) + prefix_size,
                               actual.data() + prefix_size, suffix_size, &bytes_read) ||
            bytes_read != suffix_size) return false;
    }
    return std::equal(expected.begin(), expected.end(), actual.begin());
}

bool HookManager::Contains(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    std::scoped_lock lock(mutex_);
    for (const auto& entry : groups_) {
        const auto& group = entry.second;
        if (group.generation == generation && group.owner == owner) {
            return std::any_of(group.hooks.begin(), group.hooks.end(), [target](const HookRecord& hook) {
                return hook.chain->identity == target;
            });
        }
    }
    return false;
}

bool HookManager::Refresh(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    std::scoped_lock lock(mutex_);
    const auto* hook = FindHookLocked(GroupKey(owner, generation), target);
    if (!hook || hook->node->stopping) return false;
    return !hook->chain->managed || hook->chain->operations->Refresh();
}

bool HookManager::Enable(std::string_view owner, std::uint64_t generation, void* target) noexcept {
    using SourceState = HookChain::SourceState;
    std::scoped_lock lock(mutex_);
    auto* hook = FindHookLocked(GroupKey(owner, generation), target);
    if (!hook || hook->node->stopping) return false;
    if (hook->node->enabled) return true;

    auto& chain = *hook->chain;
    hook->node->enabled = true;
    static_cast<void>(RewireChainLocked(chain));
    if (chain.source_state == SourceState::Enabled) return true;

    bool enabled{};
    if (chain.managed) {
        enabled = chain.operations->Enable();
    } else if (chain.source_state == SourceState::Uncertain) {
        enabled = backend_->QueueEnable(chain.identity) && backend_->ApplyQueued();
    } else {
        enabled = backend_->Enable(chain.identity);
    }
    if (enabled) {
        chain.source_state = SourceState::Enabled;
        return true;
    }
    // Slot installation can fail after writing only some dispatch slots.
    if (chain.managed) chain.source_state = SourceState::Uncertain;
    hook->node->enabled = false;
    static_cast<void>(RewireChainLocked(chain));
    return false;
}

bool HookManager::EnableOwner(std::string_view owner, std::uint64_t generation) noexcept {
    using SourceState = HookChain::SourceState;
    std::scoped_lock lock(mutex_);
    const auto group = groups_.find(GroupKey(owner, generation));
    if (group == groups_.end() || group->second.stopping) return false;

    std::vector<HookRecord*> pending;
    std::vector<HookChain*> queued;
    pending.reserve(group->second.hooks.size());
    queued.reserve(group->second.hooks.size());
    for (auto& hook : group->second.hooks) {
        if (hook.node->enabled || hook.node->stopping) continue;
        pending.push_back(&hook);
        hook.node->enabled = true;
        auto& chain = *hook.chain;
        static_cast<void>(RewireChainLocked(chain));
        if (chain.source_state == SourceState::Enabled) continue;

        if (chain.managed) {
            if (!chain.operations->Enable()) {
                chain.source_state = SourceState::Uncertain;
                static_cast<void>(DisableHooksLocked(pending));
                return false;
            }
            chain.source_state = SourceState::Enabled;
        } else {
            if (!backend_->QueueEnable(chain.identity)) {
                static_cast<void>(DisableHooksLocked(pending));
                return false;
            }
            chain.source_state = SourceState::Uncertain;
            queued.push_back(&chain);
        }
    }
    if (queued.empty()) return true;
    if (!backend_->ApplyQueued()) {
        // MinHook can apply a prefix of the batch before returning an error.
        static_cast<void>(DisableHooksLocked(pending));
        return false;
    }
    for (auto* chain : queued) chain->source_state = SourceState::Enabled;
    return true;
}

bool HookManager::DisableOwner(std::string_view owner, std::uint64_t generation) noexcept {
    std::scoped_lock lock(mutex_);
    const auto group = groups_.find(GroupKey(owner, generation));
    return group != groups_.end() && DisableGroupLocked(group->second);
}

bool HookManager::DisableGroupLocked(OwnerGroup& group) noexcept {
    std::vector<HookRecord*> hooks;
    hooks.reserve(group.hooks.size());
    for (auto hook = group.hooks.rbegin(); hook != group.hooks.rend(); ++hook) {
        hooks.push_back(&*hook);
    }
    return DisableHooksLocked(hooks);
}

bool HookManager::DisableHooksLocked(std::span<HookRecord* const> hooks) noexcept {
    using SourceState = HookChain::SourceState;
    bool disabled_all = true;
    std::vector<HookChain*> queued;
    queued.reserve(hooks.size());
    for (auto* hook : hooks) {
        hook->node->enabled = false;
        auto& chain = *hook->chain;
        if (RewireChainLocked(chain) || chain.source_state == SourceState::Disabled) continue;

        if (chain.managed) {
            const bool disabled = chain.operations->Disable();
            chain.source_state = disabled ? SourceState::Disabled : SourceState::Uncertain;
            disabled_all = disabled && disabled_all;
        } else if (backend_->QueueDisable(chain.identity)) {
            chain.source_state = SourceState::Uncertain;
            queued.push_back(&chain);
        } else {
            disabled_all = false;
        }
    }
    if (!queued.empty()) {
        if (!backend_->ApplyQueued()) return false;
        for (auto* chain : queued) chain->source_state = SourceState::Disabled;
    }
    return disabled_all;
}

bool HookManager::Remove(
    std::string_view owner, std::uint64_t generation, void* target,
    std::chrono::milliseconds callback_timeout) noexcept {
    using SourceState = HookChain::SourceState;
    const auto key = GroupKey(owner, generation);
    std::shared_ptr<PluginScope> callback_scope;
    {
        std::scoped_lock lock(mutex_);
        auto* hook = FindHookLocked(key, target);
        if (!hook) return false;
        hook->node->stopping = true;
        hook->node->enabled = false;
        auto& chain = *hook->chain;
        if (!RewireChainLocked(chain) && chain.source_state != SourceState::Disabled) {
            bool disabled{};
            if (chain.managed) {
                disabled = chain.operations->Disable();
            } else if (chain.source_state == SourceState::Uncertain) {
                disabled = backend_->QueueDisable(chain.identity) && backend_->ApplyQueued();
            } else {
                disabled = backend_->Disable(chain.identity);
            }
            if (!disabled) {
                if (chain.managed) chain.source_state = SourceState::Uncertain;
                return false;
            }
            chain.source_state = SourceState::Disabled;
        }
        callback_scope = hook->callback_scope;
    }
    if (!callback_scope->BeginStop(callback_timeout)) return false;

    std::scoped_lock lock(mutex_);
    const auto group = groups_.find(key);
    if (group == groups_.end()) return false;
    auto& hooks = group->second.hooks;
    const auto hook = std::find_if(hooks.begin(), hooks.end(), [&](const HookRecord& candidate) {
        return candidate.callback_scope == callback_scope;
    });
    if (hook == hooks.end() || !hook->chain->Detach(hook->node, backend_.get())) return false;
    if (hook->chain->nodes.empty()) chains_.erase(target);
    static_cast<void>(callback_scope->Release(hook->ledger_token));
    hooks.erase(hook);
    if (hooks.empty() && !group->second.stopping) groups_.erase(group);
    return true;
}

bool HookManager::RemoveOwner(
    std::string_view owner, std::uint64_t generation,
    std::chrono::milliseconds callback_timeout) noexcept {
    const auto key = GroupKey(owner, generation);
    std::shared_ptr<PluginScope> owner_scope;
    std::vector<std::shared_ptr<PluginScope>> callback_scopes;
    bool disabled_all{};
    {
        std::scoped_lock lock(mutex_);
        const auto group = groups_.find(key);
        if (group == groups_.end()) return false;
        auto& state = group->second;
        state.stopping = true;
        owner_scope = state.scope;
        callback_scopes.reserve(state.hooks.size());
        for (auto hook = state.hooks.rbegin(); hook != state.hooks.rend(); ++hook) {
            hook->node->stopping = true;
            callback_scopes.push_back(hook->callback_scope);
        }
        disabled_all = DisableGroupLocked(state);
    }

    const auto deadline = callback_timeout == std::chrono::milliseconds::max()
        ? std::chrono::steady_clock::time_point::max()
        : std::chrono::steady_clock::now() + callback_timeout;
    const auto remaining = [&] {
        if (deadline == std::chrono::steady_clock::time_point::max()) {
            return std::chrono::milliseconds::max();
        }
        const auto now = std::chrono::steady_clock::now();
        return now >= deadline ? std::chrono::milliseconds::zero()
            : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    };
    if (!owner_scope->BeginStop(remaining())) return false;
    for (const auto& scope : callback_scopes) {
        if (!scope->BeginStop(remaining())) return false;
    }

    std::scoped_lock lock(mutex_);
    const auto group = groups_.find(key);
    if (group == groups_.end() || group->second.scope != owner_scope) return false;
    auto& hooks = group->second.hooks;
    bool success = disabled_all;
    for (auto hook = hooks.begin(); hook != hooks.end();) {
        auto& chain = *hook->chain;
        if (!chain.Detach(hook->node, backend_.get())) {
            success = false;
            ++hook;
            continue;
        }
        if (chain.nodes.empty()) chains_.erase(chain.identity);
        static_cast<void>(hook->callback_scope->Release(hook->ledger_token));
        hook = hooks.erase(hook);
    }
    if (hooks.empty()) groups_.erase(group);
    return success;
}

PluginScope::CallbackLease HookManager::AcquireCallback(
    std::string_view owner, std::uint64_t generation) noexcept {
    std::shared_ptr<PluginScope> scope;
    {
        std::scoped_lock lock(mutex_);
        const auto group = groups_.find(GroupKey(owner, generation));
        if (group == groups_.end() || group->second.stopping) return {};
        scope = group->second.scope;
    }
    return scope->AcquireCallback(generation);
}

PluginScope::CallbackLease HookManager::AcquireCallback(
    std::string_view owner, std::uint64_t generation, void* target) noexcept {
    std::shared_ptr<PluginScope> scope;
    {
        std::scoped_lock lock(mutex_);
        const auto* hook = FindHookLocked(GroupKey(owner, generation), target);
        if (!hook || hook->node->stopping) return {};
        scope = hook->callback_scope;
    }
    return scope->AcquireCallback(generation);
}

std::vector<HookRecordView> HookManager::Snapshot() const {
    std::vector<HookRecordView> result;
    std::scoped_lock lock(mutex_);
    for (const auto& entry : groups_) {
        const auto& group = entry.second;
        for (const auto& hook : group.hooks) {
            result.push_back({group.owner, group.generation, hook.label, hook.chain->identity, hook.node->enabled});
        }
    }
    std::sort(result.begin(), result.end(), [](const HookRecordView& left, const HookRecordView& right) {
        if (left.owner != right.owner) return left.owner < right.owner;
        if (left.generation != right.generation) return left.generation < right.generation;
        return left.label < right.label;
    });
    return result;
}

}  // namespace cabbird
