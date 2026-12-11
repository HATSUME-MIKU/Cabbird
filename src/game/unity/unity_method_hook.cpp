#include "cabbird/unity_method_hook.hpp"
#include "cabbird/adapter_service_registry.hpp"
#include "cabbird/il2cpp.hpp"
#include "cabbird/unity_metadata.hpp"
#include "cabbird/sdk/services/il2cpp.h"
#include <Windows.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cabbird {
namespace {
using Bytes = std::vector<std::uint8_t>;
using Json = nlohmann::json;
struct Block { std::size_t rva{}; Bytes bytes; };
struct Candidate {
    std::string id;
    Bytes exported, invoke, dispatch;
    std::size_t call{}, load{}, pointer{}, virtual_store{}, copy{};
    Block initializer, direct, lookup, allocation;
    struct Body { std::string id; Bytes bytes; bool requires_info{}; };
    std::map<std::string, Body, std::less<>> bodies;
};
struct Profile { std::vector<Candidate> candidates; std::string error; };
std::atomic<std::shared_ptr<const Profile>> g_profile;
struct MethodHookEntry {
    void* ingress{};
    void* canonical{};
};
std::mutex g_method_hook_entries_mutex;
std::unordered_map<const il2cpp::MethodInfo*, MethodHookEntry> g_method_hook_entries;
struct Layout {
    std::size_t pointer{}, flags{}, direct{}, virtual_pointer{}, mirror{}, klass{}, slot{}, count{}, vtable{}, stride{}, virtual_method{};
    std::uint8_t mask{};
};
CabbirdStatusV1 Status(std::uint32_t code) { return {code,0,{nullptr,0}}; }
Bytes ParseBytes(const Json& value) {
    const auto text = value.get<std::string>();
    Bytes bytes;
    std::string digits;
    for (const char c : text) if (c != ' ' && c != '\t' && c != '-') digits.push_back(c);
    if (digits.empty() || digits.size() % 2 || digits.size() > 8192) throw std::runtime_error("Invalid method hook instruction bytes");
    for (std::size_t i=0;i<digits.size();i+=2) {
        unsigned n{};
        const auto parsed=std::from_chars(digits.data()+i,digits.data()+i+2,n,16);
        if(parsed.ec!=std::errc{} || parsed.ptr!=digits.data()+i+2) throw std::runtime_error("Invalid method hook instruction bytes");
        bytes.push_back(static_cast<std::uint8_t>(n));
    }
    return bytes;
}
std::size_t Rva(const Json& value) {
    if(value.is_number_unsigned()) return value.get<std::size_t>();
    auto text=value.get<std::string>();std::string_view input(text);int base=10;
    if(input.starts_with("0x")){input.remove_prefix(2);base=16;}
    std::size_t n{};const auto parsed=std::from_chars(input.data(),input.data()+input.size(),n,base);
    if(parsed.ec!=std::errc{}||parsed.ptr!=input.data()+input.size()) throw std::runtime_error("Invalid method hook evidence RVA");
    return n;
}
Block ParseBlock(const Json& value) { return {Rva(value.at("rva")), ParseBytes(value.at("bytes"))}; }
bool Read(const void* address,void* destination,std::size_t bytes) noexcept {
    SIZE_T read{};
    return ReadProcessMemory(GetCurrentProcess(),address,destination,bytes,&read)&&read==bytes;
}
template<class T> bool ReadAt(const void* base,std::size_t offset,T& value) noexcept {
    return Read(static_cast<const std::uint8_t*>(base)+offset,&value,sizeof(value));
}
bool Executable(const void* address,HMODULE module,std::size_t bytes=1) noexcept {
    MEMORY_BASIC_INFORMATION memory{};
    if(!address||!VirtualQuery(address,&memory,sizeof(memory))||memory.AllocationBase!=module||
        memory.State!=MEM_COMMIT||(memory.Protect&(PAGE_GUARD|PAGE_NOACCESS)))return false;
    const auto p=memory.Protect&0xff;
    const auto offset=reinterpret_cast<std::uintptr_t>(address)-reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
    return (p==PAGE_EXECUTE||p==PAGE_EXECUTE_READ||p==PAGE_EXECUTE_READWRITE||p==PAGE_EXECUTE_WRITECOPY)&&
        offset<memory.RegionSize&&bytes<=memory.RegionSize-offset;
}
bool Match(const void* address,HMODULE module,const Bytes& expected) {
    if(!Executable(address,module,expected.size()))return false;
    Bytes found(expected.size());
    return Read(address,found.data(),found.size())&&found==expected;
}
const std::uint8_t* Relative(const void* address,std::uint8_t opcode) {
    std::array<std::uint8_t,5> bytes{};
    if(!Read(address,bytes.data(),bytes.size())||bytes[0]!=opcode)return nullptr;
    std::int32_t displacement{};std::memcpy(&displacement,bytes.data()+1,4);
    return static_cast<const std::uint8_t*>(address)+5+displacement;
}
void Expect(const Bytes& bytes,std::size_t at,std::initializer_list<std::uint8_t> expected) {
    if(at>bytes.size()||expected.size()>bytes.size()-at||!std::equal(expected.begin(),expected.end(),bytes.data()+at))
        throw std::runtime_error("Method dispatch instructions do not prove their layout");
}
std::uint32_t U32(const Bytes& bytes,std::size_t at) {
    std::uint32_t n{};if(at>bytes.size()||sizeof(n)>bytes.size()-at)throw std::runtime_error("Truncated dispatch layout instruction");
    std::memcpy(&n,bytes.data()+at,sizeof(n));return n;
}
Layout Validate(const Candidate& c,HMODULE module) {
    const auto* exported=reinterpret_cast<const void*>(il2cpp::Functions().il2cpp_runtime_invoke);
    if(c.exported.size()!=5||!Match(exported,module,c.exported))throw std::runtime_error("Runtime invoker export bytes changed");
    const auto* invoke=Relative(exported,0xe9);
    if(!Match(invoke,module,c.invoke)||c.call>c.invoke.size()||c.invoke.size()-c.call<5)
        throw std::runtime_error("Runtime invoker body changed");
    const auto* dispatch=Relative(invoke+c.call,0xe8);
    if(!Match(dispatch,module,c.dispatch))throw std::runtime_error("Runtime invoker dispatch body changed");
    // The pointer offset must be proved by the runtime invoker's actual load.
    Expect(c.dispatch,c.load,{0x48,0x8b});
    std::size_t decoded{};
    const auto modrm=c.dispatch.at(c.load+2);
    if(modrm==0x09)decoded=0;
    else if(modrm==0x49)decoded=c.dispatch.at(c.load+3);
    else if(modrm==0x89)decoded=U32(c.dispatch,c.load+3);
    else throw std::runtime_error("Unsupported runtime method-pointer load");
    if(decoded!=c.pointer||c.pointer%alignof(void*)||c.pointer>512)throw std::runtime_error("Runtime method-pointer offset is not proved");
    const auto proof=[&](const Block& block)->const Bytes&{
        const auto* address=reinterpret_cast<const std::uint8_t*>(module)+block.rva;
        if(!Match(address,module,block.bytes))throw std::runtime_error("Method hot dispatch evidence changed");
        return block.bytes;
    };
    const auto& init=proof(c.initializer);const auto& direct=proof(c.direct);
    const auto& lookup=proof(c.lookup);const auto& allocation=proof(c.allocation);
    Expect(init,0,{0x80,0x49});Expect(init,4,{0xe8});Expect(init,9,{0x48,0x89,0x43});Expect(init,16,{0x48,0x8b,0x43});
    Layout l;l.pointer=c.pointer;l.flags=init.at(2);l.mask=init.at(3);l.direct=init.at(12);l.klass=init.at(19);
    Expect(init,c.virtual_store,{0x48,0x89,0x53});l.virtual_pointer=init.at(c.virtual_store+3);
    Expect(init,c.copy,{0x48,0x8b,0x43,static_cast<std::uint8_t>(l.direct),0x48,0x89,0x03,0x48,0x89,0x43});l.mirror=init.at(c.copy+10);
    Expect(direct,0,{0xf6,0x42,static_cast<std::uint8_t>(l.flags),l.mask,0x74});Expect(direct,6,{0x48,0x8b,0x42,static_cast<std::uint8_t>(l.direct)});
    Expect(lookup,0,{0x0f,0xb7,0x4b});Expect(lookup,4,{0x49,0x8b,0x03,0x48,0x83,0xc1});Expect(lookup,11,{0x48,0x03,0xc9,0x48,0x8b,0x3c,0xc8});
    l.slot=lookup.at(3);l.virtual_method=sizeof(void*);
    Expect(allocation,0,{0x0f,0xb7,0x85});Expect(allocation,7,{0x48,0x03,0xd8,0x48,0x8b,0xd3,0x48,0xc1,0xe2,0x04,0x48,0x81,0xc2});
    l.count=U32(allocation,3);l.stride=std::size_t{1}<<allocation.at(16);l.vtable=U32(allocation,20);
    if(l.pointer!=0||l.flags>=128||!l.mask||(l.mask&(l.mask-1))||l.direct>=128||l.direct%alignof(void*)||
        l.virtual_pointer>=128||l.virtual_pointer%alignof(void*)||l.mirror!=sizeof(void*)||l.direct==l.virtual_pointer||
        l.klass%alignof(void*)||l.slot%alignof(std::uint16_t)||l.count>=512||l.count%alignof(std::uint16_t)||
        l.vtable>=512||l.vtable%alignof(void*)||lookup.at(10)*l.stride!=l.vtable+l.virtual_method)
        throw std::runtime_error("Method dispatch layout consistency check failed");
    return l;
}
struct Dispatch { void* entry{};const void* klass{};bool interpreted{};std::vector<void**> slots; };
Dispatch Resolve(const il2cpp::MethodInfo* method,const Layout& l,HMODULE module,void* original=nullptr,void* detour=nullptr) {
    Dispatch result;void* native{};std::uint8_t flags{};
    if(!method||!ReadAt(method,l.pointer,native)||!ReadAt(method,l.flags,flags))
        throw std::runtime_error("Method dispatch entry is unavailable or no longer owned");
    void* canonical{};
    if(ResolveUnityMethodHookCanonicalEntry(method,native,&canonical))native=canonical;
    if(!Executable(native,module))
        throw std::runtime_error("Method dispatch entry is unavailable or no longer owned");
    if(!(flags&l.mask)){
        if(detour)throw std::runtime_error("Method changed from interpreted to AOT");
        result.entry=native;return result;
    }
    void* entry{};
    if(!ReadAt(method,l.direct,entry))throw std::runtime_error("Interpreted direct entry is unreadable");
    if(ResolveUnityMethodHookCanonicalEntry(method,entry,&canonical))entry=canonical;
    if(!Executable(entry,module)||(detour&&entry!=original))throw std::runtime_error("Interpreted effective entry changed");
    result.entry=entry;result.interpreted=true;
    const auto aliases_entry=[&](void* value){
        void* verified{};
        if(ResolveUnityMethodHookCanonicalEntry(method,value,&verified))value=verified;
        return value==entry;
    };
    for(const auto offset:{l.direct,l.pointer,l.mirror,l.virtual_pointer}){
        void* value{};if(!ReadAt(method,offset,value))throw std::runtime_error("Method dispatch alias is unreadable");
        if(aliases_entry(value))result.slots.push_back(reinterpret_cast<void**>(reinterpret_cast<std::uintptr_t>(method)+offset));
    }
    std::uint16_t slot{};
    if(!ReadAt(method,l.klass,result.klass)||!ReadAt(method,l.slot,slot)||!result.klass||
        il2cpp::Functions().il2cpp_method_get_class(method)!=result.klass)
        throw std::runtime_error("Method dispatch declaring identity changed");
    if(slot!=UINT16_MAX){
        std::uint16_t count{};if(!ReadAt(result.klass,l.count,count))throw std::runtime_error("Method vtable count is unreadable");
        if(slot<count){
            auto* address=reinterpret_cast<std::uint8_t*>(const_cast<void*>(result.klass))+l.vtable+slot*l.stride;
            void* value{};const void* actual{};
            if(!ReadAt(address,0,value)||!ReadAt(address,l.virtual_method,actual))throw std::runtime_error("Method vtable identity is unreadable");
            if(actual==method&&aliases_entry(value))result.slots.push_back(reinterpret_cast<void**>(address));
        }
    }
    std::sort(result.slots.begin(),result.slots.end());result.slots.erase(std::unique(result.slots.begin(),result.slots.end()),result.slots.end());
    if(result.slots.empty())throw std::runtime_error("Interpreted method has no verified dispatch aliases");
    return result;
}
class SlotHook final:public HookOperations {
    struct Slot{void** address{};bool patched{};DWORD protection{};};
public:
    SlotHook(const il2cpp::MethodInfo* method,Layout layout,HMODULE module,const Dispatch& dispatch)
        :method_(method),layout_(layout),module_(module),original_(dispatch.entry),klass_(dispatch.klass){
        for(auto* slot:dispatch.slots)slots_.push_back({slot});
    }
    bool Create(void* ingress,void** original)noexcept override{
        if(!ingress||!original||detour_)return false;
        detour_=ingress;*original=original_;return true;
    }
    bool Enable() noexcept override {
        if (coverage_lost_ || !detour_) return false;
        if (!registered_) {
            if (!RegisterCanonicalEntry()) return false;
            registered_ = true;
        }
        for (auto& slot : slots_) {
            if (Exchange(slot, original_, detour_, true)) continue;
            coverage_lost_ = !Disable();
            return false;
        }
        active_ = true;
        return true;
    }
    bool Disable()noexcept override{
        bool ok=true;for(auto it=slots_.rbegin();it!=slots_.rend();++it)if(it->patched||it->protection)ok=Exchange(*it,detour_,original_,false)&&ok;
        if(ok){active_=false;if(registered_){UnregisterCanonicalEntry();registered_=false;}}return ok;
    }
    bool Remove()noexcept override{return Disable();}
    bool Refresh() noexcept override {
        if (coverage_lost_) return false;
        try {
            for (const auto& slot : slots_) {
                void* current{};
                if (!Read(slot.address, &current, sizeof(current)) ||
                    (current != detour_ && current != original_)) {
                    throw std::runtime_error("Previously verified method dispatch alias changed");
                }
            }
            const auto dispatch = Resolve(method_, layout_, module_, original_, detour_);
            if (dispatch.klass != klass_) throw std::runtime_error("Method declaring identity changed");
            for (auto* address : dispatch.slots) {
                auto found = std::find_if(slots_.begin(), slots_.end(), [address](const auto& slot) {
                    return slot.address == address;
                });
                if (found == slots_.end()) {
                    slots_.push_back({address});
                    found = std::prev(slots_.end());
                }
                if (active_ && !Exchange(*found, original_, detour_, true))
                    throw std::runtime_error("Method dispatch refresh lost ownership");
            }
            return true;
        } catch (...) {
            coverage_lost_ = true;
            Disable();
            return false;
        }
    }
private:
    bool RegisterCanonicalEntry()noexcept{
        try{
            std::scoped_lock lock(g_method_hook_entries_mutex);
            const auto [found,inserted]=g_method_hook_entries.try_emplace(method_,MethodHookEntry{detour_,original_});
            return inserted||(found->second.ingress==detour_&&found->second.canonical==original_);
        }catch(...){return false;}
    }
    void UnregisterCanonicalEntry()noexcept{
        std::scoped_lock lock(g_method_hook_entries_mutex);
        const auto found=g_method_hook_entries.find(method_);
        if(found!=g_method_hook_entries.end()&&found->second.ingress==detour_&&found->second.canonical==original_)
            g_method_hook_entries.erase(found);
    }
    bool Exchange(Slot& slot,void* expected,void* desired,bool installing)noexcept{
        if(slot.protection){DWORD ignored{};if(!VirtualProtect(slot.address,sizeof(void*),slot.protection,&ignored))return false;slot.protection=0;}
        if(installing&&slot.patched){void* current{};if(Read(slot.address,&current,sizeof(current))&&current==desired)return true;}
        MEMORY_BASIC_INFORMATION memory{};const auto address=reinterpret_cast<std::uintptr_t>(slot.address);
        if(address%alignof(void*)||!VirtualQuery(slot.address,&memory,sizeof(memory))||memory.State!=MEM_COMMIT||
            (memory.Protect&(PAGE_GUARD|PAGE_NOACCESS))||memory.RegionSize<sizeof(void*)||
            address-reinterpret_cast<std::uintptr_t>(memory.BaseAddress)>memory.RegionSize-sizeof(void*))return false;
        const auto p=memory.Protect&0xff;
        if(p!=PAGE_READWRITE&&p!=PAGE_WRITECOPY&&p!=PAGE_EXECUTE_READWRITE&&p!=PAGE_EXECUTE_WRITECOPY)
            if(!VirtualProtect(slot.address,sizeof(void*),(p==PAGE_EXECUTE||p==PAGE_EXECUTE_READ)?PAGE_EXECUTE_READWRITE:PAGE_READWRITE,&slot.protection))return false;
        const auto observed=InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot.address),desired,expected);
        const bool owned=observed==expected||(installing&&observed==desired);
        if(owned)slot.patched=installing;
        if(!installing&&observed!=expected)slot.patched=false;
        if(slot.protection){DWORD ignored{};if(!VirtualProtect(slot.address,sizeof(void*),slot.protection,&ignored))return false;slot.protection=0;}
        return !installing||owned;
    }
    const il2cpp::MethodInfo* method_{};Layout layout_;HMODULE module_{};void* original_{};void* detour_{};const void* klass_{};
    std::vector<Slot> slots_;bool active_{},coverage_lost_{},registered_{};
};
struct Preparation {
    const CabbirdUnityMethodHookRequestV1* request;
    const HookManager& hooks;
    UnityMethodHookPlan* plan;
    std::string* error;
};
CabbirdStatusV1 CABBIRD_CALL Prepare(void* raw,const CabbirdIl2CppApiV2*){
    auto& p=*static_cast<Preparation*>(raw);
    try{
        const auto profile=std::atomic_load(&g_profile);
        if(!profile||!profile->error.empty())throw std::runtime_error(profile?profile->error:"Method hook Profile is not loaded");
        const auto module=GetModuleHandleW(L"GameAssembly.dll");
        const Candidate* candidate{};Layout layout;
        for(const auto& c:profile->candidates){try{layout=Validate(c,module);candidate=&c;break;}catch(const std::exception&){}}
        if(!candidate)throw std::runtime_error("Method hook instruction evidence does not match this runtime");
        CabbirdUnityMethodResultV1 metadata{};
        metadata.struct_size = sizeof(metadata);
        const il2cpp::MethodInfo* method{};
        const auto status = ResolveUnityMetadataMethodHandle(
            &p.request->method, &metadata, &method, /*allow_host_managed_ingress=*/true);
        if(status.code!=CABBIRD_STATUS_V1_OK){if(status.message.data)*p.error=std::string(status.message.data,status.message.size);return status;}
        const auto dispatch=Resolve(method,layout,module);
        if(p.request->abi_evidence.size){
            const std::string key(p.request->abi_evidence.data,p.request->abi_evidence.size);
            const auto found=candidate->bodies.find(key);
            if (found == candidate->bodies.end() || (found->second.requires_info && !dispatch.interpreted))
                throw std::runtime_error("Method native ABI evidence did not match");
            const auto& bytes = found->second.bytes;
            const bool matches = dispatch.interpreted
                ? Match(dispatch.entry, module, bytes)
                : Executable(dispatch.entry, module, bytes.size()) &&
                    p.hooks.MatchesNativeOriginal(dispatch.entry, bytes);
            if (!matches) throw std::runtime_error("Method native ABI evidence did not match");
        }
        p.plan->identity=dispatch.interpreted?const_cast<il2cpp::MethodInfo*>(method):dispatch.entry;
        p.plan->original=dispatch.entry;
        if(dispatch.interpreted){p.plan->flags=CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED;p.plan->operations=std::make_shared<SlotHook>(method,layout,module,dispatch);}
        return Status(CABBIRD_STATUS_V1_OK);
    }catch(const std::exception& e){*p.error=e.what();return Status(CABBIRD_STATUS_V1_UNAVAILABLE);}
    catch(...){*p.error="Method hook preparation failed";return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Admission(void*,const CabbirdIl2CppApiV2*){return Status(CABBIRD_STATUS_V1_OK);}
}
bool ResolveUnityMethodHookCanonicalEntry(
    const il2cpp::MethodInfo* method,const void* observed_entry,void** canonical_entry)noexcept{
    if(canonical_entry)*canonical_entry=nullptr;
    if(!method||!observed_entry||!canonical_entry)return false;
    std::scoped_lock lock(g_method_hook_entries_mutex);
    const auto found=g_method_hook_entries.find(method);
    if(found==g_method_hook_entries.end()||found->second.ingress!=observed_entry)return false;
    *canonical_entry=found->second.canonical;
    return true;
}
void LoadUnityMethodHookProfile(const std::filesystem::path& source)noexcept{
    std::shared_ptr<Profile> profile;
    try{
        profile=std::make_shared<Profile>();
        std::ifstream input(source,std::ios::binary);const auto document=Json::parse(input);
        const auto& runtime=document.at("methodHookProfile");
        if(runtime.at("schemaVersion")!=1||runtime.at("module")!="GameAssembly.dll"||runtime.at("methodEntry").at("export")!="il2cpp_runtime_invoke")throw std::runtime_error("Invalid method hook Profile header");
        for(const auto& c:runtime.at("methodEntry").at("candidates")){
            Candidate entry;entry.id=c.at("id").get<std::string>();entry.exported=ParseBytes(c.at("exportBytes"));
            entry.invoke=ParseBytes(c.at("invokeBodyBytes"));entry.dispatch=ParseBytes(c.at("dispatchBodyBytes"));
            entry.call=c.at("dispatchCallOffset").get<std::size_t>();entry.load=c.at("methodPointerLoadOffset").get<std::size_t>();entry.pointer=c.at("methodPointerOffset").get<std::size_t>();
            bool found{};
            for(const auto& hot:runtime.at("hotDispatch").at("candidates"))if(hot.at("id")==entry.id){
                if(found)throw std::runtime_error("Duplicate method hook dispatch candidate");found=true;
                entry.initializer=ParseBlock(hot.at("initializer"));entry.direct=ParseBlock(hot.at("directCall"));entry.lookup=ParseBlock(hot.at("virtualLookup"));entry.allocation=ParseBlock(hot.at("vtableAllocation"));
                entry.virtual_store=hot.at("initializer").at("virtualStoreOffset").get<std::size_t>();entry.copy=hot.at("initializer").at("pointerCopyOffset").get<std::size_t>();
            }
            if(!found)throw std::runtime_error("Method hook dispatch candidate is missing");
            if(const auto bodies=runtime.find("hookBodies");bodies!=runtime.end())for(auto key=bodies->begin();key!=bodies->end();++key)
                for(const auto& body:key.value())if(body.at("id")==entry.id)
                    entry.bodies.emplace(key.key(),Candidate::Body{entry.id,ParseBytes(body.at("bytes")),body.at("requiresMethodInfo").get<bool>()});
            profile->candidates.push_back(std::move(entry));
        }
    }catch(const std::exception& e){
        if(profile)try{profile->error=e.what();profile->candidates.clear();}catch(...){profile.reset();}
    }catch(...){profile.reset();}
    std::atomic_store(&g_profile,std::shared_ptr<const Profile>(std::move(profile)));
}
CabbirdStatusV1 PrepareUnityMethodHook(
    const CabbirdUnityMethodHookRequestV1& request, const HookManager& hooks,
    UnityMethodHookPlan& plan, std::string& error) noexcept {
    plan={};error.clear();
    const auto* runtime=static_cast<const CabbirdIl2CppServiceV2*>(ProcessAdapterServices().Query(CABBIRD_IL2CPP_SERVICE_V2_ID,2));
    if(!runtime||runtime->struct_size<sizeof(*runtime)||!runtime->with_runtime_v2)return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    Preparation p{&request, hooks, &plan, &error};
    return runtime->with_runtime_v2(runtime->user, Prepare, &p);
}
CabbirdStatusV1 RefreshUnityMethodHookDomain()noexcept{
    const auto* runtime=static_cast<const CabbirdIl2CppServiceV2*>(ProcessAdapterServices().Query(CABBIRD_IL2CPP_SERVICE_V2_ID,2));
    return runtime&&runtime->with_runtime_v2?runtime->with_runtime_v2(runtime->user,Admission,nullptr):Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
}
