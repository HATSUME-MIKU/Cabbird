#include "map_scan.hpp"
#include "map_scan_geometry.hpp"
#include "map_scan_packet.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace special_kibo {
using namespace cabbird::sdk;
using Runtime = il2cpp::Context;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Clock = std::chrono::steady_clock;
using Position = detail::Position;

namespace {
constexpr auto kSendMethodName = "SendMsg";
constexpr auto kSendReturnType = "System.Void";
constexpr std::array kSendParameterTypes{"NetMsgData", "Lens.Framework.Managers.NetChannel"};
} // namespace

struct MapScan::Impl {
    inline static std::recursive_mutex sendMutex;
    inline static Impl* active{};
    inline static std::uintptr_t originalStorage{};
    inline static std::atomic<std::uintptr_t> lastOriginal{};
    const Localizer& text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    detail::PacketLayout packet;
    std::uint32_t radius{};
    bool available{}, bound{}, scanning{}, collecting{}, suspended{}, sent{}, needsRestore{};
    std::atomic_bool packetFailed{};
    std::int32_t lastMap{}, mapId{};
    std::uint64_t uuid{};
    DWORD gameThread{};
    std::uint16_t opcode{};
    CabbirdUnityMethodHookInfoV1 hookInfo{sizeof(hookInfo)};
    const Method* sendMethod{};
    CabbirdIl2CppGCHandleV1 network{}, worldMap{}, stateService{};
    CabbirdIl2CppClassV1* aliveClass{};
    const Method *worldCreated{}, *getWorld{}, *worldStarted{}, *getMap{}, *getScene{}, *scenePrepared{},
        *getControl{}, *getEntity{}, *getNetwork{}, *getUuid{}, *getWorldMap{}, *getIds{}, *getDynamicIds{},
        *getPosition{}, *fillMoveInfo{}, *markDirty{}, *getServiceProxy{}, *requestUpdate{},
        *toServerPosition{}, *factory{}, *positionX{}, *positionY{}, *positionZ{};
    std::vector<std::int32_t> ids;
    std::vector<Position> points, centers;
    Position origin;
    std::size_t cursor{}, index{};
    std::array<std::int32_t, 3> encoded{};
    Clock::time_point armedAt{}, reportedAt{};
    std::mutex statusMutex;
    StatusSnapshot publishedStatus;

    template<class T> static const T* Query(const Host& host, std::string_view id) {
        const auto service = host.Query<T>(id);
        return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
    }
    Impl(const Host& host, const Localizer& localizer) : text(localizer) {
        core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        try {
            if (!core || !core->read_memory || !core->write_memory || !core->log ||
                !metadata || !metadata->resolve_method || !metadata->resolve_instance_field ||
                !hooks || !hooks->create || !hooks->refresh ||
                !hooks->release || !hooks->begin_callback || !hooks->end_callback)
                throw std::runtime_error(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
            auto profile = LoadProfile(host, "compatibility.profile.json",
                {"ap", "GameAssembly.dll", "il2cpp", "special-kibo-map-scan-v1"});
            if (!profile) throw std::runtime_error(profile.error());
            const auto& p = profile.value();
            packet.objectClass = p.Value("objectClass", 64, alignof(void*));
            packet.listCount = p.Value("listCount", 256, alignof(std::int32_t));
            packet.listItems = p.Value("listItems", 256, alignof(void*));
            packet.arrayLength = p.Value("arrayLength", 128, alignof(void*));
            packet.optionalHas = p.Value("optionalHas", 7);
            packet.optionalValue = p.Value("optionalValue", 4, alignof(std::int32_t));
            packet.optionalWideValue = p.Value("optionalWideValue", 8, alignof(std::uint64_t));
            radius = p.Value("coverageRadiusMeters", 1000);
            if (!radius) throw std::runtime_error("coverageRadiusMeters");
            available = true;
        } catch (const std::exception& error) { LogFailure(error.what()); }
        catch (...) { LogFailure("CABBIRD_STATUS_V1_FAILED"); }
        if (!available) publishedStatus.phase = ScanPhase::Unavailable;
    }
    void PublishStatus(ScanPhase phase, std::int32_t sceneId, std::size_t completed = 0,
        std::size_t total = 0) noexcept {
        const std::lock_guard lock(statusMutex);
        publishedStatus = {phase, sceneId, completed, total};
    }
    void PublishFailure(ScanPhase phase) noexcept {
        const std::lock_guard lock(statusMutex);
        publishedStatus.phase = phase;
    }
    void LogFailure(std::string_view detail) const noexcept {
        if (!core || !core->log) return;
        try {
            const std::array args{detail};
            core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(text.Format(
                "log.scan-failed", "Special Kibo map scan failed: {0}", args)));
        } catch (...) {}
    }
    static std::runtime_error HookError(std::string_view operation, CabbirdStatusV1 status) {
        const auto code = std::to_string(status.code);
        const auto message = status.message.data
            ? std::string(status.message.data, status.message.size)
            : std::string{};
        return std::runtime_error(std::string(operation) + " (code=" + code + ": " + message + ")");
    }
    void LogSummary(bool finished) const {
        const auto scene = std::to_string(mapId);
        const auto count = std::to_string(centers.size());
        const std::array<std::string_view, 2> args{scene, count};
        core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(finished
            ? text.Format("log.scan-complete", "Special Kibo map scan completed: map {0}, {1} areas", args)
            : text.Format("log.scan-started", "Special Kibo map scan started: map {0}, {1} areas", args)));
    }
    template<class T> T Read(std::uintptr_t address) const {
        T value{};
        if (!Succeeded(core->read_memory(core->user, address,
            {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)})))
            throw std::runtime_error("cabbird.core.read_memory");
        return value;
    }
    template<class T> static T Field(const Runtime& r, Object* object, const char* name, const char* type) {
        const auto& api = r.Functions();
        if (!object) throw std::runtime_error(name);
        auto* field = r.FindField(api.il2cpp_object_get_class(object), name);
        if (!field || (api.il2cpp_field_get_flags(field) & 0x10U) ||
            r.TypeName(api.il2cpp_field_get_type(field)) != type) throw std::runtime_error(name);
        T value{};
        api.il2cpp_field_get_value(object, field, &value);
        return value;
    }
    const Method* Resolve(const Runtime& r, const char* ns, const char* cls, const char* name,
        const char* result, bool isStatic, std::initializer_list<const char*> args = {}) const {
        const std::string type = *ns ? std::string(ns) + "." + cls : cls;
        std::vector<CabbirdStringViewV1> parameters;
        for (auto* arg : args) parameters.push_back(StringView(arg));
        const CabbirdUnityMethodRequestV1 request{sizeof(request), static_cast<std::uint32_t>(isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE),
            StringView("GameAssembly.dll"), StringView(type), StringView(name), StringView(result), parameters.data(), parameters.size()};
        CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
        if (!Succeeded(metadata->resolve_method(metadata->user, &request, &resolved))) throw std::runtime_error(type + "." + name);
        const auto* method = r.FindMethodBySignature(r.FindClassAnyImage(ns, cls), name, args);
        if (!method) throw std::runtime_error(type + "." + name);
        return method;
    }
    std::uint32_t Offset(const char* cls, const char* field, const char* type, std::uint32_t size) const {
        const CabbirdUnityFieldRequestV1 request{sizeof(request), size, StringView(cls), StringView(field), StringView(type)};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        if (!Succeeded(metadata->resolve_instance_field(metadata->user, &request, &result))) throw std::runtime_error(std::string(cls) + "." + field);
        return result.offset;
    }
    static Object* Invoke(const Runtime& r, const Method* method, Object* object = nullptr, void** args = nullptr) {
        Object* result{};
        if (!r.Invoke(method, object, args, &result)) throw std::runtime_error("il2cpp_runtime_invoke");
        return result;
    }
    template<class T> static T Value(const Runtime& r, Object* value) {
        if (!value) throw std::runtime_error("il2cpp_object_unbox");
        return *static_cast<const T*>(r.Functions().il2cpp_object_unbox(value));
    }
    static std::int32_t Enum(const Runtime& r, const char* ns, const char* cls, const char* name, const char* type) {
        const auto& api = r.Functions();
        auto* field = r.FindField(r.FindClassAnyImage(ns, cls), name);
        if (!field || !(api.il2cpp_field_get_flags(field) & 0x10U) ||
            r.TypeName(api.il2cpp_field_get_type(field)) != type) throw std::runtime_error(name);
        std::int32_t value{};
        api.il2cpp_field_static_get_value(field, &value);
        return value;
    }
    Object* Make(const Runtime& r, const char* cls) const {
        const auto& api = r.Functions();
        auto* typeClass = r.FindClassAnyImage("Protocal.Cs", cls);
        if (!typeClass) throw std::runtime_error(cls);
        auto* type = api.il2cpp_type_get_object(api.il2cpp_class_get_type(typeClass));
        void* args[]{type};
        return Invoke(r, factory, nullptr, args);
    }
    void Bind(const Runtime& r) {
        if (bound) return;
        worldCreated = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldCreated", "System.Boolean", true);
        getWorld = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_Instance", "Lens.Gameplay.Modules.Azur.AzurWorld", true);
        worldStarted = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldStarted", "System.Boolean", false);
        getMap = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_CurWorldId", "System.Int32", false);
        getScene = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_service", "Azur.Gameplay.World.Service.SceneService", true);
        scenePrepared = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "get_IsScenePrepared", "System.Boolean", false);
        getControl = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityManager", "get_ControllingEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", true);
        getEntity = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityHandle", "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity", false);
        getNetwork = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "AliveEntity", "get_moveNetwork", "Lens.Gameplay.Modules.BigWorld.Service.MoveNetwork", false);
        getUuid = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "get_UUID", "System.UInt64", false);
        fillMoveInfo = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "FillMoveInfo", "System.Void", false, {"Protocal.Cs.MoveInfo"});
        getWorldMap = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldMapMgr", "Azur.Gameplay.World.WorldMapMgr", true);
        getPosition = Resolve(r, "Azur.Gameplay.World", "WorldMapMgr", "GetWorldMapCreatePos", "System.Boolean", false, {"System.Int32", "UnityEngine.Vector3&"});
        getIds = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "GetObjectsIdByType", "System.Collections.Generic.List<System.Int32>", false, {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
        getDynamicIds = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "GetObjectsIdByTypeFromRebornPos", "System.Collections.Generic.List<System.Int32>", false, {"Lens.Gameplay.Modules.Azur.EWorldObjectType"});
        factory = Resolve(r, "", "ProtoFactory", "Get", "System.Object", true, {"System.Type"});
        toServerPosition = Resolve(r, "", "ProtoHelper", "ToServerPos", "Protocal.Cs.Position", true, {"UnityEngine.Vector3"});
        positionX = Resolve(r, "Protocal.Cs", "Position", "get_x", "System.Int32", false);
        positionY = Resolve(r, "Protocal.Cs", "Position", "get_y", "System.Int32", false);
        positionZ = Resolve(r, "Protocal.Cs", "Position", "get_z", "System.Int32", false);
        // The current dispatch entry may already point to another plugin's detour.
        auto* netManager = r.FindClassAnyImage("Azur.Gameplay.Core.Net", "NetManager");
        if (!netManager) throw std::runtime_error("Azur.Gameplay.Core.Net.NetManager");
        const auto& api = r.Functions();
        const Method* matchedSendMethod{};
        void* methodIterator{};
        while (const auto* candidate = api.il2cpp_class_get_methods(netManager, &methodIterator)) {
            const auto* name = api.il2cpp_method_get_name(candidate);
            if (!name || std::string_view(name) != kSendMethodName ||
                api.il2cpp_method_get_param_count(candidate) != kSendParameterTypes.size() ||
                r.TypeName(api.il2cpp_method_get_return_type(candidate)) != kSendReturnType) continue;
            std::uint32_t implementationFlags{};
            if ((api.il2cpp_method_get_flags(candidate, &implementationFlags) & 0x10U) == 0 ||
                r.TypeName(api.il2cpp_method_get_param(candidate, 0)) != kSendParameterTypes[0] ||
                r.TypeName(api.il2cpp_method_get_param(candidate, 1)) != kSendParameterTypes[1]) continue;
            if (matchedSendMethod) throw std::runtime_error("Azur.Gameplay.Core.Net.NetManager.SendMsg is ambiguous");
            matchedSendMethod = candidate;
        }
        if (!matchedSendMethod) throw std::runtime_error("Azur.Gameplay.Core.Net.NetManager.SendMsg");
        sendMethod = matchedSendMethod;
        markDirty = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "MarkDirty", "System.Void", false);
        getServiceProxy = Resolve(r, "", "ServiceProxy", "get_Instance", "ServiceProxy", true);
        requestUpdate = Resolve(r, "", "ServiceProxy", "RequestUpdate", "System.Void", false, {"IServiceUpdate"});
        aliveClass = r.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "AliveEntity");
        packet.stateClass = reinterpret_cast<std::uintptr_t>(r.FindClassAnyImage("Protocal.Cs", "StateUpdate"));
        packet.opcode = Offset("NetMsgData", "<msgId>k__BackingField", "System.UInt16", 2);
        packet.data = Offset("NetMsgData", "protoData", "ProtoBuf.IExtensible", sizeof(void*));
        packet.stateMove = Offset("Protocal.Cs.StateUpdate", "<moveMsg>k__BackingField", "Protocal.Cs.MoveMsg", sizeof(void*));
        packet.moveMap = Offset("Protocal.Cs.MoveMsg", "__pbn__mapId", "System.Nullable<System.UInt32>", 8);
        packet.moves = Offset("Protocal.Cs.MoveMsg", "<moves>k__BackingField", "System.Collections.Generic.List<Protocal.Cs.MoveItem>", sizeof(void*));
        packet.itemUuid = Offset("Protocal.Cs.MoveItem", "__pbn__uuid", "System.Nullable<System.UInt64>", 16);
        packet.itemInfo = Offset("Protocal.Cs.MoveItem", "<info>k__BackingField", "Protocal.Cs.MoveInfo", sizeof(void*));
        packet.position = Offset("Protocal.Cs.MoveInfo", "<pos>k__BackingField", "Protocal.Cs.Position", sizeof(void*));
        std::size_t axis{};
        for (auto* name : {"__pbn__x", "__pbn__y", "__pbn__z"})
            packet.axes[axis++] = Offset("Protocal.Cs.Position", name, "System.Nullable<System.Int32>", 8);
        if (!aliveClass || !packet.stateClass || packet.axes[0] + 8 > packet.axes[1] ||
            packet.axes[1] + 8 > packet.axes[2] || packet.axes[2] - packet.axes[0] + 8 > 64)
            throw std::runtime_error("Protocal.Cs.Position");
        const auto state = Enum(r, "Protocal.ProtoID", "CSProtoIDType", "CSProtoStateUpdate", "Protocal.ProtoID.CSProtoIDType");
        if (state <= 0 || state > 65535) throw std::runtime_error("CSProtoStateUpdate");
        opcode = static_cast<std::uint16_t>(state);
        ValidateLayout(r);
        bound = true;
    }
    void ValidateLayout(const Runtime& r) {
        const auto& api = r.Functions();
        auto* state = Make(r, "StateUpdate");
        auto* move = Make(r, "MoveMsg");
        auto* item = Make(r, "MoveItem");
        auto* position = Make(r, "Position");
        const std::array objects{state, move, item, position};
        std::array<CabbirdIl2CppGCHandleV1, objects.size()> handles{};
        struct Roots { const CabbirdIl2CppApiV1& api; decltype(handles)& handles;
            ~Roots() { for (auto h : handles) if (h) api.il2cpp_gchandle_free(h); } } roots{api, handles};
        for (std::size_t i{}; i < objects.size(); ++i) {
            if (!objects[i]) throw std::runtime_error("ProtoFactory.Get");
            handles[i] = api.il2cpp_gchandle_new(objects[i], false);
        }
        if (Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(state) + packet.objectClass) != packet.stateClass)
            throw std::runtime_error("objectClass");
        auto* list = Field<Object*>(r, move, "<moves>k__BackingField", "System.Collections.Generic.List<Protocal.Cs.MoveItem>");
        const auto* add = r.FindMethodBySignature(api.il2cpp_object_get_class(list), "Add", {"Protocal.Cs.MoveItem"});
        if (!add || r.TypeName(api.il2cpp_method_get_return_type(add)) != "System.Void") throw std::runtime_error("List<MoveItem>.Add");
        void* args[]{item}; Invoke(r, add, list, args);
        auto* array = Field<Object*>(r, list, "_items", "Protocal.Cs.MoveItem[]");
        const auto listAddress = reinterpret_cast<std::uintptr_t>(list), arrayAddress = reinterpret_cast<std::uintptr_t>(array);
        packet.arrayHeader = static_cast<std::uint32_t>(r.ArrayElementBase());
        Object* first{};
        if (!packet.arrayHeader || Read<std::int32_t>(listAddress + packet.listCount) != 1 ||
            Read<Object*>(listAddress + packet.listItems) != array || !r.ArrayReferenceAt(array, 0, &first) || first != item ||
            Read<Object*>(arrayAddress + packet.arrayHeader) != item ||
            Read<std::uintptr_t>(arrayAddress + packet.arrayLength) != api.il2cpp_array_length(array)) throw std::runtime_error("List<MoveItem>");
        std::uint64_t value = 0x123456789ABCULL;
        void* uuidArgs[]{&value};
        Invoke(r, Resolve(r, "Protocal.Cs", "MoveItem", "set_uuid", "System.Void", false, {"System.UInt64"}), item, uuidArgs);
        const auto itemAddress = reinterpret_cast<std::uintptr_t>(item) + packet.itemUuid;
        if (Read<std::uint8_t>(itemAddress + packet.optionalHas) != 1 ||
            Read<std::uint64_t>(itemAddress + packet.optionalWideValue) != value) throw std::runtime_error("Nullable<UInt64>");
        std::int32_t coordinate = -123456;
        void* coordinateArgs[]{&coordinate};
        Invoke(r, Resolve(r, "Protocal.Cs", "Position", "set_x", "System.Void", false, {"System.Int32"}), position, coordinateArgs);
        const auto positionAddress = reinterpret_cast<std::uintptr_t>(position) + packet.axes[0];
        if (Read<std::uint8_t>(positionAddress + packet.optionalHas) != 1 ||
            Read<std::int32_t>(positionAddress + packet.optionalValue) != coordinate) throw std::runtime_error("Nullable<Int32>");
    }
    struct Scene { std::int32_t id{}; Object* map{}; Object* control{}; bool prepared{}; };
    Object* Control(const Runtime& r) const {
        const auto& api = r.Functions();
        auto* handle = Invoke(r, getControl);
        if (!handle) return nullptr;
        auto* entity = Invoke(r, getEntity, handle);
        if (!entity || !api.il2cpp_class_is_assignable_from(aliveClass, api.il2cpp_object_get_class(entity))) return nullptr;
        return Invoke(r, getNetwork, entity);
    }
    Scene Ready(const Runtime& r) const {
        if (!Value<bool>(r, Invoke(r, worldCreated))) return {};
        auto* world = Invoke(r, getWorld);
        if (!world) return {};
        const auto id = Value<std::int32_t>(r, Invoke(r, getMap, world));
        auto* scene = Invoke(r, getScene);
        if (!id) return {};
        auto* map = scene ? Field<Object*>(r, scene, "map", "Azur.Gameplay.World.Service.Map.MapService") : nullptr;
        const bool prepared = map && Value<bool>(r, Invoke(r, worldStarted, world)) &&
            Value<bool>(r, Invoke(r, scenePrepared, map));
        return {id, map, Control(r), prepared};
    }
    void AppendIds(const Runtime& r, Object* list) {
        // ServerMap.GetDynamicObjectsIdByType returns null for an empty type.
        if (!list) return;
        const auto& api = r.Functions();
        const auto count = Field<std::int32_t>(r, list, "_size", "System.Int32");
        auto* array = Field<Object*>(r, list, "_items", "System.Int32[]");
        if (count < 0 || count > 30000 || api.il2cpp_array_length(array) < static_cast<std::uint32_t>(count))
            throw std::runtime_error("List<Int32>._size");
        if (!count) return;
        const auto itemCount = static_cast<std::size_t>(count);
        const auto begin = ids.size(); ids.resize(begin + itemCount);
        if (!Succeeded(core->read_memory(core->user, reinterpret_cast<std::uintptr_t>(array) + packet.arrayHeader,
            {reinterpret_cast<std::uint8_t*>(ids.data() + begin), itemCount * sizeof(std::int32_t)}))) throw std::runtime_error("List<Int32>._items");
    }
    void Begin(const Runtime& r, const Scene& scene) {
        mapId = lastMap = scene.id;
        scanning = collecting = true;
        PublishStatus(ScanPhase::Collecting, mapId);
        const auto& api = r.Functions();
        network = api.il2cpp_gchandle_new(scene.control, false);
        uuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
        worldMap = api.il2cpp_gchandle_new(Invoke(r, getWorldMap), false);
        auto* proxy = Invoke(r, getServiceProxy);
        auto* services = Field<Object*>(r, proxy, "m_ServiceData", "System.Collections.Generic.Dictionary<System.Type,IService>");
        const auto* getItem = r.FindMethodBySignature(api.il2cpp_object_get_class(services), "get_Item", {"System.Type"});
        auto* serviceClass = r.FindClassAnyImage("", "StateUpdateService");
        if (!getItem || !serviceClass || r.TypeName(api.il2cpp_method_get_return_type(getItem)) != "IService") throw std::runtime_error("ServiceProxy.StateUpdateService");
        auto* serviceType = api.il2cpp_type_get_object(api.il2cpp_class_get_type(serviceClass));
        void* serviceArgs[]{serviceType};
        auto* service = Invoke(r, getItem, services, serviceArgs);
        if (!service || api.il2cpp_object_get_class(service) != serviceClass) throw std::runtime_error("StateUpdateService");
        stateService = api.il2cpp_gchandle_new(service, false);
        if (!network || !worldMap || !stateService || !uuid) throw std::runtime_error("MoveNetwork.UUID");
        auto* info = Make(r, "MoveInfo");
        const auto root = api.il2cpp_gchandle_new(info, false);
        struct Root { const CabbirdIl2CppApiV1& api; CabbirdIl2CppGCHandleV1 handle;
            ~Root() { api.il2cpp_gchandle_free(handle); } } guard{api, root};
        void* args[]{info};
        Invoke(r, fillMoveInfo, scene.control, args);
        auto* position = Field<Object*>(r, info, "<pos>k__BackingField", "Protocal.Cs.Position");
        const auto* toClient = Resolve(r, "", "ProtoHelper", "ToClientPos", "UnityEngine.Vector3", true, {"Protocal.Cs.Position"});
        void* positionArgs[]{position};
        origin = Value<Position>(r, Invoke(r, toClient, nullptr, positionArgs));
        for (auto* name : {"FixedEnemies", "RandomEnemies"}) {
            auto type = Enum(r, "Lens.Gameplay.Modules.Azur", "EWorldObjectType", name, "Lens.Gameplay.Modules.Azur.EWorldObjectType");
            void* staticArgs[]{&mapId, &type}; AppendIds(r, Invoke(r, getIds, scene.map, staticArgs));
            void* dynamicArgs[]{&type}; AppendIds(r, Invoke(r, getDynamicIds, scene.map, dynamicArgs));
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }
    void Encode(const Runtime& r, Position position) {
        void* args[]{&position};
        auto* value = Invoke(r, toServerPosition, nullptr, args);
        encoded = {Value<std::int32_t>(r, Invoke(r, positionX, value)),
            Value<std::int32_t>(r, Invoke(r, positionY, value)), Value<std::int32_t>(r, Invoke(r, positionZ, value))};
    }
    void Report(const Runtime& r) {
        Invoke(r, markDirty, r.Functions().il2cpp_gchandle_get_target(network));
        auto* service = r.Functions().il2cpp_gchandle_get_target(stateService);
        void* args[]{service};
        Invoke(r, requestUpdate, Invoke(r, getServiceProxy), args);
    }
    void Arm(const Runtime& r) {
        if (index < centers.size()) Encode(r, centers[index]);
        sent = false;
        armedAt = Clock::now();
        Report(r);
    }
    void Collect(const Runtime& r) {
        const auto& api = r.Functions();
        auto* owner = api.il2cpp_gchandle_get_target(worldMap);
        const auto end = (std::min)(cursor + 128, ids.size());
        for (; cursor < end; ++cursor) {
            auto id = ids[cursor]; Position position{}; void* args[]{&id, &position};
            if (!Value<bool>(r, Invoke(r, getPosition, owner, args))) continue;
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) throw std::runtime_error("TDWorldmap.Position");
            points.push_back(position);
        }
        if (cursor < ids.size()) return;
        centers = detail::SelectCoverageCenters(points, static_cast<float>(radius));
        points.clear();
        detail::OrderCenters(centers, origin);
        LogSummary(false);
        if (centers.empty()) {
            Finish(r, false);
            PublishStatus(ScanPhase::Complete, mapId);
            return;
        }
        const std::array parameterTypes{StringView(kSendParameterTypes[0]), StringView(kSendParameterTypes[1])};
        const CabbirdUnityMethodHookRequestV1 request{
            sizeof(request),
            {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_STATIC, StringView("GameAssembly.dll"),
                StringView("Azur.Gameplay.Core.Net.NetManager"), StringView(kSendMethodName),
                StringView(kSendReturnType), parameterTypes.data(), parameterTypes.size()},
            reinterpret_cast<void*>(&Send), &originalStorage, StringView("special-kibo.map-scan"), {}};
        gameThread = GetCurrentThreadId();
        CabbirdStatusV1 status{};
        {
            // Serialize the host's ABI output writes with callbacks entering during create.
            const std::lock_guard lock(sendMutex);
            active = this;
            status = hooks->create(hooks->user, &request, &hookInfo);
            if (originalStorage) lastOriginal.store(originalStorage, std::memory_order_release);
            if (!hookInfo.handle.id) active = nullptr;
        }
        if (!Succeeded(status)) {
            scanning = false;
            throw HookError(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID ".create", status);
        }
        collecting = false;
        PublishStatus(ScanPhase::Scanning, mapId, 0, centers.size());
        Arm(r);
    }
    using SendFunction = void(CABBIRD_CALL*)(Object*, std::uint32_t, const Method*);
    static void CABBIRD_CALL Send(Object* message, std::uint32_t channel, const Method* method) noexcept {
        Impl* self{};
        CabbirdGenerationHandleV1 lease{};
        std::uintptr_t original{};
        {
            const std::lock_guard lock(sendMutex);
            original = lastOriginal.load(std::memory_order_acquire);
            // A callback nested in create can see the new slot before create returns.
            if (originalStorage && originalStorage != original) {
                original = originalStorage;
                lastOriginal.store(original, std::memory_order_release);
            }
            if (active && Succeeded(active->hooks->begin_callback(active->hooks->user, active->hookInfo.handle, &lease)))
                self = active;
        }
        struct Lease { Impl* self; CabbirdGenerationHandleV1 handle;
            ~Lease() { if (self) static_cast<void>(self->hooks->end_callback(self->hooks->user, handle)); } } guard{self, lease};
        try {
            // Hooks access prepared packet memory only. IL2CPP invocation stays
            // inside the synchronous Game callback supplied to Tick/Cleanup.
            if (self && GetCurrentThreadId() == self->gameThread && self->scanning && !self->collecting &&
                !self->suspended && !self->packetFailed.load() &&
                (!(self->hookInfo.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) || method == self->sendMethod)) {
                const auto result = detail::ProcessReport(*self->core, self->packet,
                    reinterpret_cast<std::uintptr_t>(message), self->opcode, static_cast<std::uint32_t>(self->mapId), self->uuid,
                    self->index < self->centers.size(), self->encoded);
                if (result == detail::PacketResult::Replaced) {
                    if (!self->sent) self->reportedAt = Clock::now();
                    self->sent = true; self->needsRestore = true;
                }
                if (result == detail::PacketResult::Observed) self->needsRestore = false;
                if (result == detail::PacketResult::Failed) self->packetFailed.store(true);
            }
        } catch (...) { self->packetFailed.store(true); }
        if (original) {
            try { reinterpret_cast<SendFunction>(original)(message, channel, method); }
            catch (...) { if (self) self->packetFailed.store(true); }
        }
    }
    void Finish(const Runtime& r, bool restoreReport) {
        scanning = false;
        if (hookInfo.handle.id) {
            const auto status = hooks->release(hooks->user, hookInfo.handle);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND)
                throw HookError(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID ".release", status);
            const std::lock_guard lock(sendMutex);
            active = nullptr;
            hookInfo = {sizeof(hookInfo)};
        }
        if (restoreReport && needsRestore) {
            const auto current = Ready(r);
            if (current.id == mapId && current.control && Value<std::uint64_t>(r, Invoke(r, getUuid, current.control)) == uuid)
                Report(r);
        }
        const auto& api = r.Functions();
        if (network) { api.il2cpp_gchandle_free(network); network = {}; }
        if (worldMap) { api.il2cpp_gchandle_free(worldMap); worldMap = {}; }
        if (stateService) { api.il2cpp_gchandle_free(stateService); stateService = {}; }
        ids.clear(); points.clear(); centers.clear(); cursor = index = 0;
        sent = needsRestore = collecting = suspended = false;
        packetFailed.store(false);
    }
    void Tick(const Runtime& r) {
        if (!scanning && hookInfo.handle.id) {
            Finish(r, true);
            return;
        }
        if (!available) return;
        Bind(r);
        if (scanning && hookInfo.handle.id) {
            const auto status = hooks->refresh(hooks->user, hookInfo.handle);
            if (!Succeeded(status)) throw HookError(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID ".refresh", status);
        }
        const auto scene = Ready(r);
        if (!scene.id) {
            if (scanning) Finish(r, true);
            lastMap = 0;
            PublishStatus(ScanPhase::Waiting, 0);
            return;
        }
        if (scanning && scene.id != mapId) {
            Finish(r, true);
        }
        {
            const std::lock_guard lock(statusMutex);
            if (publishedStatus.mapId != scene.id) publishedStatus = {ScanPhase::Waiting, scene.id};
        }
        // Temporary preparation/control gaps are not map visits. Keep a finished
        // map latched, and resume an unfinished route when control returns.
        if (!scene.prepared || !scene.control) { suspended = true; return; }
        const auto controlUuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
        if (scanning && controlUuid != uuid) {
            const auto& api = r.Functions();
            auto replacement = api.il2cpp_gchandle_new(scene.control, false);
            if (!replacement) throw std::runtime_error("MoveNetwork.UUID");
            api.il2cpp_gchandle_free(network);
            network = replacement; uuid = controlUuid;
            suspended = true;
        }
        if (suspended) {
            suspended = false;
            if (scanning && !collecting) Arm(r);
        }
        if (!scanning) {
            if (scene.id == lastMap || !scene.control) return;
            Begin(r, scene);
        }
        if (collecting) { Collect(r); return; }
        if (packetFailed.load()) throw std::runtime_error("cabbird.core.read_memory/write_memory");
        if (index == centers.size() && !needsRestore) {
            const auto total = centers.size();
            LogSummary(true);
            Finish(r, false);
            PublishStatus(ScanPhase::Complete, mapId, total, total);
            return;
        }
        if (sent && Clock::now() - reportedAt >= std::chrono::milliseconds(70)) {
            ++index;
            PublishStatus(ScanPhase::Scanning, mapId, index, centers.size());
            Arm(r);
        }
        else if (Clock::now() - armedAt >= std::chrono::seconds(8)) throw std::runtime_error("CSProtoStateUpdate");
        else if (!sent) Report(r);
    }
};

MapScan::MapScan(const Host& host, const Localizer& text) : impl_(std::make_unique<Impl>(host, text)) {}
MapScan::~MapScan() = default;
void MapScan::Tick(const Runtime& r) noexcept {
    try { impl_->Tick(r); return; }
    catch (const std::exception& error) { impl_->LogFailure(error.what()); }
    catch (...) { impl_->LogFailure("CABBIRD_STATUS_V1_FAILED"); }
    if (!impl_->bound) impl_->available = false;
    // A stopped scan with a retained hook has already attempted release this frame.
    if (impl_->scanning || !impl_->hookInfo.handle.id) {
        try { impl_->Finish(r, true); }
        catch (const std::exception& error) {
            impl_->available = false;
            impl_->LogFailure(error.what());
        } catch (...) { impl_->available = false; }
    }
    impl_->PublishFailure(impl_->available ? ScanPhase::Failed : ScanPhase::Unavailable);
}
CabbirdStatusV1 MapScan::Cleanup(const Runtime& r) noexcept {
    try {
        impl_->Finish(r, true);
        impl_->lastMap = 0;
        impl_->PublishStatus(ScanPhase::Waiting, 0);
        return Ok();
    }
    catch (const std::exception& error) { impl_->LogFailure(error.what()); }
    catch (...) {}
    impl_->PublishFailure(ScanPhase::Unavailable);
    return {CABBIRD_STATUS_V1_FAILED, 0, {}};
}
bool MapScan::Stopped() const noexcept { return !impl_->hookInfo.handle.id && !impl_->network && !impl_->worldMap && !impl_->stateService; }
bool MapScan::InProgress() const noexcept { return impl_->scanning || impl_->hookInfo.handle.id != 0; }
StatusSnapshot MapScan::GetStatus() const {
    const std::lock_guard lock(impl_->statusMutex);
    return impl_->publishedStatus;
}
} // namespace special_kibo
