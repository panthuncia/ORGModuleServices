#include <ORGModuleServices/Modules/DeviceInfoService.h>

#include <cstddef>

#include <rhi_interop.h>
#if defined(_WIN32) && BASICRHI_ENABLE_D3D12
#include <rhi_interop_dx12.h>
#endif

namespace org::modules {

DeviceInfo QueryDeviceInfo(rhi::Device device) {
    DeviceInfo info;
    if (!device) return info;

    rhi::D3D12DeviceInfo d3d12{};
    rhi::VulkanDeviceInfo vulkan{};
    if (rhi::QueryNativeDevice(device, rhi::RHI_IID_D3D12_DEVICE, &d3d12, sizeof(d3d12)) && d3d12.device) {
        info.backend = rhi::Backend::D3D12;
    } else if (rhi::QueryNativeDevice(device, rhi::RHI_IID_VK_DEVICE, &vulkan, sizeof(vulkan)) && vulkan.device) {
        info.backend = rhi::Backend::Vulkan;
    }

    AdapterFeatureInfo adapter{};
    if (rhi::IsOk(device.QueryFeatureInfo(&adapter.header))) {
        size_t length = 0;
        while (length < sizeof(adapter.name) && adapter.name[length] != '\0') ++length;
        info.adapterName.assign(adapter.name, length);
        info.vendorId = adapter.vendorId;
        info.deviceId = adapter.deviceId;
    }
    ShaderFeatureInfo shader{};
    if (rhi::IsOk(device.QueryFeatureInfo(&shader.header))) {
        info.maxShaderModel = shader.maxShaderModel;
        info.waveOps = shader.waveOps;
        info.int64ShaderOps = shader.int64ShaderOps;
        info.atomicInt64OnTypedResource = shader.atomicInt64OnTypedResource;
        info.atomicInt64OnGroupShared = shader.atomicInt64OnGroupShared;
        info.atomicInt64OnDescriptorHeapResources = shader.atomicInt64OnDescriptorHeapResources;
    }
    MeshShaderFeatureInfo mesh{};
    if (rhi::IsOk(device.QueryFeatureInfo(&mesh.header))) info.meshShaders = mesh.meshShader;
    RayTracingFeatureInfo rayTracing{};
    if (rhi::IsOk(device.QueryFeatureInfo(&rayTracing.header))) info.rayQuery = rayTracing.rayQuery;

#if defined(_WIN32) && BASICRHI_ENABLE_D3D12
    // BasicRHI's feature queries carry no lane counts; D3D12 reports them in OPTIONS1.
    if (ID3D12Device* native = rhi::dx12::get_device(device)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
        if (SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options, sizeof(options)))) {
            info.waveLaneCountMin = options.WaveLaneCountMin;
            info.waveLaneCountMax = options.WaveLaneCountMax;
            info.totalLaneCount = options.TotalLaneCount;
        }
    }
#endif
    return info;
}

} // namespace org::modules
