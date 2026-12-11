#pragma once
#include "cabbird/hook_manager.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"
#include <filesystem>
#include <memory>
#include <string>

namespace cabbird {
namespace il2cpp { struct MethodInfo; }

struct UnityMethodHookPlan {
    void* identity{};
    void* original{};
    std::uint32_t flags{};
    std::shared_ptr<HookOperations> operations;
};
// A managed MethodInfo may temporarily expose the host's dispatch ingress in
// its method pointer. Only the exact registered ingress for this exact method
// is translated back to its verified original entry.
[[nodiscard]] bool ResolveUnityMethodHookCanonicalEntry(
    const il2cpp::MethodInfo* method, const void* observed_entry,
    void** canonical_entry) noexcept;
// Lifecycle prepares immutable compatibility evidence; Game does no Profile I/O.
void LoadUnityMethodHookProfile(const std::filesystem::path& source) noexcept;
CabbirdStatusV1 PrepareUnityMethodHook(
    const CabbirdUnityMethodHookRequestV1& request, const HookManager& hooks,
    UnityMethodHookPlan& plan, std::string& error) noexcept;
CabbirdStatusV1 RefreshUnityMethodHookDomain() noexcept;
// Host only: ScopedPlatformServices validates a live generation callback lease first.
CabbirdStatusV1 InvokeUnityMethodHookRuntime(CabbirdIl2CppCallbackV2 callback, void* user) noexcept;
}
