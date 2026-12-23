// The module host services without a device: service lookup by id and version, the default host's settings, commands,
// panels, shader interfaces and telemetry, the pass revision helpers, and the ABI and scene contract constants (most of those are
// static_asserts, so this file compiling is half the test). The record helpers are only compiled.
#include <ORGModuleServices/Modules/CommandService.h>
#include <ORGModuleServices/Modules/DebugPanelService.h>
#include <ORGModuleServices/Modules/DefaultModuleHost.h>
#include <ORGModuleServices/Modules/DeviceInfoService.h>
#include <ORGModuleServices/Modules/ModuleHost.h>
#include <ORGModuleServices/Modules/ModulePipelineService.h>
#include <ORGModuleServices/Modules/ModuleRootAbi.h>
#include <ORGModuleServices/Modules/PassRevision.h>
#include <ORGModuleServices/Modules/ReadbackService.h>
#include <ORGModuleServices/Modules/RecordHelpers.h>
#include <ORGModuleServices/Modules/SceneContracts.h>
#include <ORGModuleServices/Modules/SettingsService.h>
#include <ORGModuleServices/Modules/ShaderInterfaceService.h>
#include <ORGModuleServices/Modules/TelemetryService.h>
#include <ORGModuleServices/Modules/UpscalerHintsService.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace org::modules;

// The contracts' layouts (beside the static_asserts in their headers).
static_assert(scene::kSceneContractsVersion == 1);
static_assert(abi::kModuleRootAbiVersion == 1);
static_assert(abi::NumMiscUintRootConstants == 48);
static_assert(abi::NumResourceDescriptorIndicesRootConstants == 64);
static_assert(abi::NumIndirectCommandSignatureRootConstants == 5);
static_assert(abi::MiscUintRootParameterIndex == 0 && abi::ResourceDescriptorIndicesRootParameterIndex == 1 &&
    abi::IndirectCommandSignatureRootSignatureIndex == 2);
static_assert(sizeof(scene::Camera) == 736);
static_assert(sizeof(scene::InstanceTransformPrefix) == 128);
static_assert(sizeof(scene::SkinningInstanceInfo) == 48);
static_assert(ModuleService<ISettingsService> && ModuleService<ICommandService> && ModuleService<IReadbackService> &&
    ModuleService<IDebugPanelService> && ModuleService<IDeviceInfoService> && ModuleService<IModulePipelineService> &&
    ModuleService<IUpscalerHintsService> && ModuleService<IShaderInterfaceService> && ModuleService<ITelemetryService>);
static_assert(std::tuple_size_v<record::MiscConstants> == abi::NumMiscUintRootConstants);

// The record helpers need a recording context, so this only compiles them, as a module pass calls them; it never runs.
[[maybe_unused]] void RecordHelperShapes(org::RecordingContext& context, const ModulePipeline& pipeline,
    const ModuleCommandSignature& signature, org::ResourceBindingToken arguments, const org::DeclaredViewToken& target,
    const org::DeclaredViewToken& cpuVisible) {
    record::MiscConstants constants{};
    record::PushMiscConstants(context, constants);
    record::DispatchCompute(context, pipeline, constants, 1);
    record::DispatchCompute(context, pipeline, constants, 4, 2, 1);
    record::DispatchComputeIndirect(context, pipeline, constants, signature, arguments);
    record::DispatchComputeIndirect(context, pipeline, constants, signature.Primary(), arguments, 0, 4, arguments, 16);
    const rhi::ColorAttachment color = record::ColorTarget(context, target, rhi::LoadOp::Clear);
    record::DrawFullscreen(context, pipeline, constants, color, 64, 64, "Fullscreen");
    record::ClearUavUint(context, target, cpuVisible, 0u);
    record::ClearUavFloat(context, target, cpuVisible, 1.0f);
}

class FakeUpscalerHints final : public IUpscalerHintsService {
public:
    void SetReactiveMask(std::shared_ptr<org::PixelBuffer> mask) override {
        ++calls;
        last = std::move(mask);
    }
    int calls = 0;
    std::shared_ptr<org::PixelBuffer> last;
};

void TestServiceLookup() {
    DefaultModuleHost host;
    IModuleHost& modules = host;
    assert(modules.GetService<ISettingsService>() == &host.Settings());
    assert(modules.GetService<ICommandService>() == &host.Commands());
    assert(modules.GetService<IDebugPanelService>() == &host.Panels());
    assert(modules.GetService<ITelemetryService>() == &host.Telemetry());
    // Not offered: missing, not an error.
    assert(modules.GetService<IReadbackService>() == nullptr);
    assert(modules.GetService<IModulePipelineService>() == nullptr);
    assert(modules.GetService<IUpscalerHintsService>() == nullptr);
    assert(modules.GetService<IDeviceInfoService>() == nullptr);  // no device given
    assert(modules.QueryService("org.modules.nothing") == nullptr);

    DeviceInfo info;
    info.totalLaneCount = 4608;
    host.SetDeviceInfo(info);
    auto* device = modules.GetService<IDeviceInfoService>();
    assert(device && device->GetDeviceInfo().totalLaneCount == 4608);

    // A service provided by the host answers; removing it makes it missing again.
    FakeUpscalerHints hints;
    host.Provide<IUpscalerHintsService>(&hints);
    auto* upscaler = modules.GetService<IUpscalerHintsService>();
    assert(upscaler == &hints);
    upscaler->SetReactiveMask(nullptr);
    assert(hints.calls == 1);
    host.Provide<IUpscalerHintsService>(nullptr);
    assert(modules.GetService<IUpscalerHintsService>() == nullptr);

    // An invalid device gives the defaults and no device info service.
    DefaultModuleHost noDevice{ rhi::Device{} };
    assert(static_cast<IModuleHost&>(noDevice).GetService<IDeviceInfoService>() == nullptr);
    assert(QueryDeviceInfo(rhi::Device{}).backend == rhi::Backend::Null);
}

void TestSettings() {
    DefaultSettingsService settings;
    ISettingsService& service = settings;

    SettingDesc enabled{ .id = "hair.enabled", .type = SettingType::Bool, .defaultValue = true, .category = "Hair" };
    SettingDesc steps{ .id = "hair.sim.steps", .type = SettingType::Int, .defaultValue = int64_t{ 4 }, .minimum = 1.0, .maximum = 16.0 };
    SettingDesc stiffness{ .id = "hair.sim.stiffness", .type = SettingType::Float, .defaultValue = 0.5, .minimum = 0.0, .maximum = 1.0 };
    SettingDesc path{ .id = "hair.render.path", .type = SettingType::Enum, .defaultValue = int64_t{ 1 },
        .enumNames = { "Direct", "Layered" } };
    SettingDesc groom{ .id = "hair.groom", .type = SettingType::String, .defaultValue = std::string("default.groom") };
    assert(service.RegisterSetting(enabled));
    assert(service.RegisterSetting(steps));
    assert(service.RegisterSetting(stiffness));
    assert(service.RegisterSetting(path));
    assert(service.RegisterSetting(groom));

    // Defaults, through the typed reads.
    assert(service.GetBool("hair.enabled") == true);
    assert(service.GetInt("hair.sim.steps") == 4);
    assert(service.GetFloat("hair.sim.stiffness") == 0.5);
    assert(service.GetInt("hair.render.path") == 1);
    assert(service.GetString("hair.groom") == "default.groom");
    assert(!service.GetSetting("hair.missing"));
    assert(service.GetBool("hair.missing", true) == true);

    // Bad registrations: no id, a default of the wrong kind, a default out of range, the same id with another type.
    assert(!service.RegisterSetting(SettingDesc{ .id = "", .type = SettingType::Bool }));
    assert(!service.RegisterSetting(SettingDesc{ .id = "x.bad", .type = SettingType::Float, .defaultValue = std::string("no") }));
    assert(!service.RegisterSetting(SettingDesc{ .id = "x.range", .type = SettingType::Int, .defaultValue = int64_t{ 9 }, .maximum = 5.0 }));
    assert(!service.RegisterSetting(SettingDesc{ .id = "hair.enabled", .type = SettingType::Int, .defaultValue = int64_t{ 0 } }));

    // Writes convert and range-check; a refused write changes nothing.
    assert(service.SetSetting("hair.sim.steps", 8.0));          // an integral double for an Int
    assert(service.GetInt("hair.sim.steps") == 8);
    assert(!service.SetSetting("hair.sim.steps", 8.5));         // not integral
    assert(!service.SetSetting("hair.sim.steps", int64_t{ 17 }));  // out of range
    assert(service.GetInt("hair.sim.steps") == 8);
    assert(service.SetSetting("hair.sim.stiffness", int64_t{ 1 }));  // an integer for a Float
    assert(service.GetFloat("hair.sim.stiffness") == 1.0);
    assert(!service.SetSetting("hair.render.path", int64_t{ 2 }));  // past the enum's names
    assert(service.SetSetting("hair.enabled", int64_t{ 0 }));        // 0 or 1 for a Bool
    assert(service.GetBool("hair.enabled") == false);
    assert(!service.SetSetting("hair.enabled", std::string("yes")));
    assert(!service.SetSetting("hair.missing", true));

    // Subscriptions run on a change only, and stop with their registration.
    int calls = 0;
    int64_t seen = 0;
    {
        Registration subscription = service.SubscribeSetting("hair.sim.steps", [&](const SettingValue& value) {
            ++calls;
            seen = std::get<int64_t>(value);
        });
        assert(subscription);
        assert(service.SetSetting("hair.sim.steps", int64_t{ 12 }));
        assert(calls == 1 && seen == 12);
        assert(service.SetSetting("hair.sim.steps", int64_t{ 12 }));  // the same value: accepted, no call
        assert(calls == 1);
        Registration moved = std::move(subscription);
        assert(!subscription && moved);
        assert(service.SetSetting("hair.sim.steps", int64_t{ 2 }));
        assert(calls == 2 && seen == 2);
    }
    assert(service.SetSetting("hair.sim.steps", int64_t{ 3 }));
    assert(calls == 2);
    assert(!service.SubscribeSetting("hair.missing", [](const SettingValue&) {}));

    // A subscriber may write another setting (callbacks run outside the lock).
    Registration chained = service.SubscribeSetting("hair.enabled", [&](const SettingValue& value) {
        service.SetSetting("hair.sim.stiffness", std::get<bool>(value) ? 0.25 : 0.75);
    });
    assert(service.SetSetting("hair.enabled", true));
    assert(service.GetFloat("hair.sim.stiffness") == 0.25);

    // Registering again keeps the value when it still fits, else resets to the default.
    assert(service.RegisterSetting(steps));
    assert(service.GetInt("hair.sim.steps") == 3);
    SettingDesc narrower = steps;
    narrower.maximum = 2.0;
    narrower.defaultValue = int64_t{ 1 };
    assert(service.RegisterSetting(narrower));
    assert(service.GetInt("hair.sim.steps") == 1);

    assert(settings.Settings().size() == 5);

    // A subscription outliving its service is harmless.
    Registration orphan;
    {
        DefaultSettingsService shortLived;
        assert(shortLived.RegisterSetting(enabled));
        orphan = shortLived.SubscribeSetting("hair.enabled", [](const SettingValue&) {});
        assert(orphan);
    }
    orphan.Reset();
}

void TestCommands() {
    DefaultModuleHost host;
    auto* commands = static_cast<IModuleHost&>(host).GetService<ICommandService>();
    assert(commands);

    std::string lastArgs;
    std::string lastName;
    Registration echo = commands->RegisterCommand({ "hair.echo", "replies with its arguments" }, [&](const CommandRequest& request) {
        lastName = std::string(request.command);
        lastArgs = std::string(request.argsJson);
        return CommandReply::Ok(R"({"state":"pending"})");
    });
    Registration fail = commands->RegisterCommand({ "hair.fail", "" }, [](const CommandRequest&) { return CommandReply::Error("no groom"); });
    Registration throws = commands->RegisterCommand({ "hair.throw", "" }, [](const CommandRequest&) -> CommandReply {
        throw std::runtime_error("hair.throw needs path");
    });
    assert(echo && fail && throws);
    assert(host.Commands().Contains("hair.echo"));
    assert(host.Commands().Commands().size() == 3);
    assert(host.Commands().Commands().front().name == "hair.echo");
    assert(host.Commands().Commands().front().help == "replies with its arguments");

    CommandReply reply = host.Dispatch("hair.echo", R"({"command":"hair.echo","path":"a.bmp"})");
    assert(reply.ok && reply.text == R"({"state":"pending"})");
    assert(lastName == "hair.echo" && lastArgs == R"({"command":"hair.echo","path":"a.bmp"})");
    reply = host.Dispatch("hair.echo", "");
    assert(reply.ok && lastArgs == "{}");

    reply = host.Dispatch("hair.fail", "{}");
    assert(!reply.ok && reply.text == "no groom");
    reply = host.Dispatch("hair.throw", "{}");
    assert(!reply.ok && reply.text == "hair.throw needs path");
    reply = host.Dispatch("hair.nothing", "{}");
    assert(!reply.ok && reply.text.find("unknown command") != std::string::npos);

    // Unregistering through the registration.
    fail.Reset();
    assert(!host.Commands().Contains("hair.fail"));
    assert(!host.Dispatch("hair.fail", "{}").ok);

    // A replacement survives the replaced registration going.
    Registration replacement = commands->RegisterCommand({ "hair.echo", "" }, [](const CommandRequest&) { return CommandReply::Ok("1"); });
    echo.Reset();
    assert(host.Commands().Contains("hair.echo"));
    reply = host.Dispatch("hair.echo", "{}");
    assert(reply.ok && reply.text == "1");
    replacement.Reset();
    assert(!host.Commands().Contains("hair.echo"));

    // A handler may register another command (handlers run outside the lock).
    Registration inner;
    Registration outer = commands->RegisterCommand({ "hair.outer", "" }, [&](const CommandRequest&) {
        inner = commands->RegisterCommand({ "hair.inner", "" }, [](const CommandRequest&) { return CommandReply::Ok(); });
        return CommandReply::Ok();
    });
    assert(host.Dispatch("hair.outer", "{}").ok);
    assert(host.Dispatch("hair.inner", "{}").ok);
}

void TestPanels() {
    DefaultModuleHost host;
    auto* panels = static_cast<IModuleHost&>(host).GetService<IDebugPanelService>();
    assert(panels);
    std::vector<std::string> drawn;
    Registration a = panels->RegisterPanel("Hair", [&] { drawn.push_back("hair"); });
    Registration b = panels->RegisterPanel("Wind", [&] { drawn.push_back("wind"); });
    assert(host.Panels().PanelCount() == 2);
    std::vector<std::string> titles;
    host.Panels().DrawPanels([&](const std::string& name, const std::function<void()>& draw) {
        titles.push_back(name);
        draw();
    });
    assert((titles == std::vector<std::string>{ "Hair", "Wind" }));
    assert((drawn == std::vector<std::string>{ "hair", "wind" }));
    a.Reset();
    assert(host.Panels().PanelCount() == 1);
}

void TestShaderInterfaces() {
    DefaultModuleHost host;
    auto* interfaces = static_cast<IModuleHost&>(host).GetService<IShaderInterfaceService>();
    assert(interfaces == &host.ShaderInterfaces());
    assert(interfaces->FindInterface("hair.view") == nullptr);

    ShaderInterface view;
    view.id = "hair.view";
    view.include = "HairHost/hairView.hlsli";
    view.resources.push_back(ShaderInterfaceResource{ "Builtin::CameraBuffer", ShaderInterfaceAccess::ShaderResource, false, std::nullopt });
    view.resources.push_back(ShaderInterfaceResource{ "Builtin::LinearDepth", ShaderInterfaceAccess::ShaderResource, true,
        std::pair<uint32_t, uint32_t>{ 0u, 1u } });
    view.defines.emplace_back("HAIR_HOST_VIEW", "1");
    interfaces->RegisterInterface(view);
    interfaces->RegisterInterface(ShaderInterface{ "hair.wind", "HairHost/hairWind.hlsli", {}, {} });
    // No id: ignored.
    interfaces->RegisterInterface(ShaderInterface{});
    // A versioned id: rejected, and not registered.
    for (const char* versioned : { "hair.view.v2", "clod.material.resolve.v3", "x.v10" }) {
        bool rejected = false;
        try {
            interfaces->RegisterInterface(ShaderInterface{ versioned, "HairHost/hairView.hlsli", {}, {} });
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        assert(rejected && interfaces->FindInterface(versioned) == nullptr);
    }
    // Not a version suffix: accepted.
    assert(!IsVersionedShaderInterfaceId("hair.v") && !IsVersionedShaderInterfaceId("hair.view2") && !IsVersionedShaderInterfaceId("v1"));
    assert(!IsVersionedShaderInterfaceId("hair.vx1") && IsVersionedShaderInterfaceId("a.v0"));

    const ShaderInterface* found = interfaces->FindInterface("hair.view");
    assert(found && found->include == "HairHost/hairView.hlsli");
    assert(found->resources.size() == 2 && found->resources[1].optional && found->resources[1].mips->second == 1u);
    assert(found->defines.size() == 1 && found->defines[0].first == "HAIR_HOST_VIEW");
    assert((host.ShaderInterfaces().InterfaceIds() == std::vector<std::string>{ "hair.view", "hair.wind" }));

    // Replacing: the new implementation answers, and the pointer to the old one stays valid.
    ShaderInterface replacement = view;
    replacement.include = "HairHost/hairView.v1b.hlsli";
    replacement.resources.clear();
    interfaces->RegisterInterface(std::move(replacement));
    const ShaderInterface* replaced = interfaces->FindInterface("hair.view");
    assert(replaced && replaced != found && replaced->include == "HairHost/hairView.v1b.hlsli" && replaced->resources.empty());
    assert(found->include == "HairHost/hairView.hlsli");
    assert(host.ShaderInterfaces().InterfaceIds().size() == 2);
}

void TestTelemetry() {
    DefaultModuleHost host;
    auto* telemetry = static_cast<IModuleHost&>(host).GetService<ITelemetryService>();
    assert(telemetry);
    assert(!host.Telemetry().Gauge("clod.pages") && !host.Telemetry().Counter("clod.pages"));
    // A gauge keeps the latest value; a counter accumulates. Gauges and counters of one name are separate.
    telemetry->SetGauge("clod.pages", 5);
    telemetry->SetGauge("clod.pages", -2);
    telemetry->AddCounter("clod.pages", 3);
    telemetry->AddCounter("clod.pages", 4);
    assert(host.Telemetry().Gauge("clod.pages") == -2);
    assert(host.Telemetry().Counter("clod.pages") == 7);
    assert(!host.Telemetry().Gauge("clod.other"));
}

void TestPassRevision() {
    std::vector<uint64_t> revision;
    AppendRevision(revision, uint32_t{ 7 });
    AppendRevision(revision, 1.0f);
    assert(revision.size() == 2 && revision[0] == 7 && revision[1] == 0x3F800000u);

    // Rows: a hash of their bytes and their count; equal rows give equal words.
    const uint32_t rows[3] = { 1, 2, 3 };
    std::vector<uint64_t> a;
    std::vector<uint64_t> b;
    AppendRevisionRows(a, rows, 3);
    AppendRevisionRows(b, rows, 3);
    assert(a == b && a.size() == 2 && a[1] == 3);
    std::vector<uint64_t> none;
    AppendRevisionRows(none, rows, 0);
    assert(none[0] == 1469598103934665603ull && none[1] == 0);

    PipelineRevisionSet pipelines;
    pipelines.Add(ModulePipeline{});
    pipelines.Add(ModulePipeline{});
    std::vector<uint64_t> words;
    pipelines.Append(words);
    assert((words == std::vector<uint64_t>{ 0, 0, 0, 0 }));
    pipelines.Clear();
    words.clear();
    pipelines.Append(words);
    assert(words.empty());
}

void TestContracts() {
    // The visibility key's depth field round-trips positive depths to within the dropped bit, and keeps their order.
    const uint64_t nearKey = scene::PackVisKeyDepth(1.5f);
    const uint64_t farKey = scene::PackVisKeyDepth(100.0f);
    assert(nearKey < farKey);
    assert(scene::UnpackVisKeyDepth(nearKey) == 1.5f);
    assert(scene::UnpackVisKeyDepth(farKey | 0x1FFFFFFFFull) == 100.0f);  // the payload does not reach the depth
    assert(scene::VisKeyDepthBits(nearKey) == (0x3FC00000u >> 1));

    // The helpers' command signatures use the indirect root parameter.
    const CommandSignatureDesc raw = RawDispatchCommandSignature();
    assert(raw.args.size() == 1 && raw.args[0].kind == rhi::IndirectArgKind::Dispatch && raw.byteStride == 12);
    const CommandSignatureDesc constants = ConstantsDispatchCommandSignature(3, 24, "Dispatch");
    assert(constants.args.size() == 2 && constants.args[0].kind == rhi::IndirectArgKind::Constant);
    assert(constants.args[0].u.rootConstants.rootIndex == abi::IndirectCommandSignatureRootSignatureIndex);
    assert(constants.args[0].u.rootConstants.num32 == 3);

    // An undeclared pipeline handle is empty and has no revision identity.
    ModulePipeline empty;
    assert(!empty && empty.PeekPayload() == nullptr && empty.GetGeneration() == 0);
    assert(!empty.Ready() && !empty.Failed());

    // A failed build is neither ready nor pending, so nothing waits for it.
    struct FailedSource final : IPipelineSource {
        std::shared_ptr<const org::PipelineStatePayload> Bound() const override { throw std::runtime_error("the build failed"); }
        const org::PipelineStatePayload* Peek() const noexcept override { return nullptr; }
        bool Ready() const noexcept override { return false; }
        bool Failed() const noexcept override { return true; }
    };
    const ModulePipeline failed{ std::make_shared<FailedSource>() };
    assert(failed && !failed.Ready() && failed.Failed());
    std::vector<uint64_t> revision;
    AppendPipelineRevision(revision, empty);
    assert((revision == std::vector<uint64_t>{ 0, 0 }));
}

} // namespace

int main() {
    TestServiceLookup();
    TestSettings();
    TestCommands();
    TestPanels();
    TestShaderInterfaces();
    TestTelemetry();
    TestPassRevision();
    TestContracts();
    std::puts("ORGModuleHostTests passed");
    return 0;
}
