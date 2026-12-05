#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <rhi.h>

// The device a module's work runs on, as plain values, so a module needs no backend interop (hair sized its team
// kernel's grid from D3D12's TotalLaneCount through rhi::dx12::get_device).
namespace org::modules {

struct DeviceInfo {
    rhi::Backend backend = rhi::Backend::Null;
    std::string adapterName;
    uint32_t vendorId = 0;  // PCI vendor: 0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel
    uint32_t deviceId = 0;

    // Lanes. 0 when the device does not say.
    uint32_t waveLaneCountMin = 0;
    uint32_t waveLaneCountMax = 0;
    uint32_t totalLaneCount = 0;  // lanes the whole GPU runs at once (D3D12 OPTIONS1 TotalLaneCount)

    ShaderModel maxShaderModel = ShaderModel::Unknown;
    bool waveOps = false;
    bool int64ShaderOps = false;
    bool atomicInt64OnTypedResource = false;
    bool atomicInt64OnGroupShared = false;
    bool atomicInt64OnDescriptorHeapResources = false;
    bool meshShaders = false;
    bool rayQuery = false;
};

class IDeviceInfoService {
public:
    static constexpr std::string_view kId = "org.modules.device-info";
    static constexpr uint32_t kVersion = 1;

    virtual ~IDeviceInfoService() = default;

    // The primary device's. Fixed for the host's life.
    virtual const DeviceInfo& GetDeviceInfo() const = 0;
};

// What a BasicRHI device reports: adapter, shader and mesh/ray query caps from its feature queries, the backend from its
// native interop, and on D3D12 the lane counts from D3D12_FEATURE_D3D12_OPTIONS1. An invalid device gives the defaults.
DeviceInfo QueryDeviceInfo(rhi::Device device);

} // namespace org::modules
