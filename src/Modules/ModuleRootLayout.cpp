#include <ORGModuleServices/Modules/ModuleRootLayout.h>

#include <iterator>

#include <ORGModuleServices/Modules/ModuleRootAbi.h>

namespace org::modules::abi {

rhi::Result CreateModulePipelineLayout(rhi::Device device, ModuleLayoutKind kind, rhi::PipelineLayoutPtr& out) noexcept {
    if (!device) return rhi::Result::InvalidArgument;

    // The parameters in root parameter order (ModuleRootAbi.h), as PSOManager::createRootSignature declares them.
    rhi::PushConstantRangeDesc pushConstants[] = {
        { rhi::ShaderStage::All, NumMiscUintRootConstants, 0, MiscUintRootSignatureIndex, rhi::PushConstantRangeType::EmulatedRootConstants },
        { rhi::ShaderStage::All, NumResourceDescriptorIndicesRootConstants, 0, ResourceDescriptorIndicesRootSignatureIndex,
            rhi::PushConstantRangeType::EmulatedRootConstants, /*descriptorIndices=*/true },
        { rhi::ShaderStage::All, NumIndirectCommandSignatureRootConstants, 0, IndirectCommandSignatureRegister,
            rhi::PushConstantRangeType::RootConstants32 },
    };
    static_assert(std::size(pushConstants) == NumRootSignatureParameters);

    rhi::SamplerDesc pointClamp{};
    pointClamp.minFilter = rhi::Filter::Nearest;
    pointClamp.magFilter = rhi::Filter::Nearest;
    pointClamp.mipFilter = rhi::MipFilter::Nearest;
    pointClamp.addressU = rhi::AddressMode::Clamp;
    pointClamp.addressV = rhi::AddressMode::Clamp;
    pointClamp.addressW = rhi::AddressMode::Clamp;

    rhi::SamplerDesc linearClamp{};
    linearClamp.minFilter = rhi::Filter::Linear;
    linearClamp.magFilter = rhi::Filter::Linear;
    linearClamp.mipFilter = rhi::MipFilter::Linear;
    linearClamp.addressU = rhi::AddressMode::Clamp;
    linearClamp.addressV = rhi::AddressMode::Clamp;
    linearClamp.addressW = rhi::AddressMode::Clamp;

    rhi::StaticSamplerDesc staticSamplers[2]{};
    staticSamplers[0].sampler = pointClamp;
    staticSamplers[0].binding = PointClampSamplerRegister;
    staticSamplers[1].sampler = linearClamp;
    staticSamplers[1].binding = LinearClampSamplerRegister;

    rhi::PipelineLayoutDesc desc{};
    desc.pushConstants = rhi::Span<rhi::PushConstantRangeDesc>(pushConstants, static_cast<uint32_t>(std::size(pushConstants)));
    desc.staticSamplers = rhi::Span<rhi::StaticSamplerDesc>(staticSamplers, static_cast<uint32_t>(std::size(staticSamplers)));
    desc.flags = kind == ModuleLayoutKind::Graphics ? rhi::PF_AllowInputAssembler : rhi::PF_None;
    return device.CreatePipelineLayout(desc, out);
}

} // namespace org::modules::abi
