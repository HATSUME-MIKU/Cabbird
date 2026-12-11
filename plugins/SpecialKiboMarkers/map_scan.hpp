#pragma once
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace special_kibo {
enum class ScanPhase { Waiting, Collecting, Scanning, Complete, Failed, Unavailable };

struct StatusSnapshot {
    ScanPhase phase{ScanPhase::Waiting};
    std::int32_t mapId{};
    std::size_t completedAreas{}, totalAreas{};
};

class MapScan final {
public:
    MapScan(const cabbird::sdk::Host&, const cabbird::sdk::Localizer&);
    ~MapScan();
    void Tick(const cabbird::sdk::il2cpp::Context&) noexcept;
    CabbirdStatusV1 Cleanup(const cabbird::sdk::il2cpp::Context&) noexcept;
    [[nodiscard]] bool Stopped() const noexcept;
    [[nodiscard]] bool InProgress() const noexcept;
    [[nodiscard]] StatusSnapshot GetStatus() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace special_kibo
