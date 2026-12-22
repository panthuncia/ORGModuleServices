// ShaderReflection::Parse: one pass over a DXC SPIR-V module's words. Pure, any thread.

#include <ORGModuleServices/ShaderReflection.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace org::services {
namespace
{
    constexpr std::uint32_t kMagic = 0x07230203;
    constexpr std::uint32_t kHeaderWords = 5;

    constexpr std::uint16_t kOpName = 5;
    constexpr std::uint16_t kOpMemberName = 6;
    constexpr std::uint16_t kOpExtInstImport = 11;
    constexpr std::uint16_t kOpExtInst = 12;
    constexpr std::uint16_t kOpFunction = 54;
    constexpr std::uint16_t kOpFunctionEnd = 56;
    constexpr std::uint16_t kOpTypeImage = 25;
    constexpr std::uint16_t kOpTypeSampler = 26;
    constexpr std::uint16_t kOpTypeSampledImage = 27;
    constexpr std::uint16_t kOpTypeArray = 28;
    constexpr std::uint16_t kOpTypeRuntimeArray = 29;
    constexpr std::uint16_t kOpTypePointer = 32;
    constexpr std::uint16_t kOpVariable = 59;
    constexpr std::uint16_t kOpDecorate = 71;
    constexpr std::uint16_t kOpMemberDecorate = 72;

    constexpr std::uint32_t kDecorationBuiltIn = 11;
    constexpr std::uint32_t kDecorationLocation = 30;
    constexpr std::uint32_t kDecorationOffset = 35;
    constexpr std::uint32_t kDecorationBinding = 33;
    constexpr std::uint32_t kDecorationDescriptorSet = 34;

    constexpr std::uint32_t kStorageUniformConstant = 0;
    constexpr std::uint32_t kStorageInput = 1;
    constexpr std::uint32_t kStorageUniform = 2;
    constexpr std::uint32_t kStorageOutput = 3;
    constexpr std::uint32_t kStorageStorageBuffer = 12;

    constexpr std::uint32_t kNone = ~0u;

    struct Id
    {
        std::uint16_t opcode = 0;
        std::uint32_t storage = kNone;
        std::uint32_t type = kNone;  // pointee for pointers, element for arrays, result type for variables
        std::uint32_t location = kNone;
        std::uint32_t binding = kNone;
        std::uint32_t set = 0;
        bool builtIn = false;
        bool referenced = false;  // named by an instruction in a function body
        bool nonSemantic = false;
        std::string name;
        std::vector<std::string> memberNames;
        std::vector<std::uint32_t> memberOffsets;
    };

    std::string LiteralString(const std::uint32_t* a_words, std::size_t a_wordCount)
    {
        return std::string(reinterpret_cast<const char*>(a_words), strnlen(reinterpret_cast<const char*>(a_words), a_wordCount * 4));
    }

    Id* At(std::vector<Id>& a_ids, std::uint32_t a_id) { return a_id < a_ids.size() ? &a_ids[a_id] : nullptr; }
    const Id* At(const std::vector<Id>& a_ids, std::uint32_t a_id) { return a_id < a_ids.size() ? &a_ids[a_id] : nullptr; }

    // A binding counts only if the code uses it. -Od builds keep every declared resource, and debug instructions name variables
    // without accessing them. A literal that equals some id can only keep a binding, which is the safe direction.
    void MarkReferenced(std::vector<Id>& a_ids, std::uint16_t a_opcode, std::uint16_t a_count, const std::uint32_t* a_operands, bool& a_inFunction)
    {
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        if (a_opcode == kOpFunction)
            a_inFunction = true;
        else if (a_opcode == kOpFunctionEnd)
            a_inFunction = false;
        else if (a_inFunction && !(a_opcode == kOpExtInst && a_count >= 4 && at(a_operands[2]) && at(a_operands[2])->nonSemantic)) {
            // An extended instruction's number is a literal. GLSL.std.450's NClamp is 80, which could pass for an id.
            for (std::uint16_t i = a_opcode == kOpExtInst ? 4 : 0; i + 1 < a_count; ++i)
                if (auto* id = at(a_operands[i]))
                    id->referenced = true;
        }
    }

    void ReadName(std::vector<Id>& a_ids, std::uint16_t a_opcode, std::uint16_t a_count, const std::uint32_t* a_operands)
    {
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        switch (a_opcode) {
        case kOpExtInstImport:
            if (auto* id = a_count >= 3 ? at(a_operands[0]) : nullptr)
                id->nonSemantic = std::string_view(reinterpret_cast<const char*>(a_operands + 1), strnlen(reinterpret_cast<const char*>(a_operands + 1), (a_count - 2) * 4)).starts_with("NonSemantic.");
            break;
        case kOpName:
            if (auto* id = a_count >= 3 ? at(a_operands[0]) : nullptr)
                id->name.assign(reinterpret_cast<const char*>(a_operands + 1), strnlen(reinterpret_cast<const char*>(a_operands + 1), (a_count - 2) * 4));
            break;
        case kOpMemberName:
            if (auto* id = a_count >= 4 ? at(a_operands[0]) : nullptr) {
                if (id->memberNames.size() <= a_operands[1])
                    id->memberNames.resize(std::size_t(a_operands[1]) + 1);
                id->memberNames[a_operands[1]] = LiteralString(a_operands + 2, a_count - 3);
            }
            break;
        default:
            break;
        }
    }

    void ReadDecoration(std::vector<Id>& a_ids, std::uint16_t a_opcode, std::uint16_t a_count, const std::uint32_t* a_operands)
    {
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        if (a_opcode == kOpMemberDecorate) {
            if (auto* id = a_count >= 5 && a_operands[2] == kDecorationOffset ? at(a_operands[0]) : nullptr) {
                if (id->memberOffsets.size() <= a_operands[1])
                    id->memberOffsets.resize(std::size_t(a_operands[1]) + 1, kNone);
                id->memberOffsets[a_operands[1]] = a_operands[3];
            }
            return;
        }
        if (auto* id = a_count >= 3 ? at(a_operands[0]) : nullptr) {
            const std::uint32_t value = a_count >= 4 ? a_operands[2] : 0;
            switch (a_operands[1]) {
            case kDecorationBuiltIn:
                id->builtIn = true;
                break;
            case kDecorationLocation:
                id->location = value;
                break;
            case kDecorationBinding:
                id->binding = value;
                break;
            case kDecorationDescriptorSet:
                id->set = value;
                break;
            default:
                break;
            }
        }
    }

    void ReadType(std::vector<Id>& a_ids, std::uint16_t a_opcode, const std::uint32_t* a_operands)
    {
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        switch (a_opcode) {
        case kOpTypeImage:
        case kOpTypeSampler:
        case kOpTypeSampledImage:
            if (auto* id = at(a_operands[0]))
                id->opcode = a_opcode;
            break;
        case kOpTypeArray:
        case kOpTypeRuntimeArray:
            if (auto* id = at(a_operands[0])) {
                id->opcode = a_opcode;
                id->type = a_operands[1];
            }
            break;
        case kOpTypePointer:
            if (auto* id = at(a_operands[0])) {
                id->opcode = a_opcode;
                id->storage = a_operands[1];
                id->type = a_operands[2];
            }
            break;
        case kOpVariable:
            if (auto* id = at(a_operands[1])) {
                id->opcode = a_opcode;
                id->type = a_operands[0];
                id->storage = a_operands[2];
            }
            break;
        default:
            break;
        }
    }

    void ReadInstruction(std::vector<Id>& a_ids, std::uint16_t a_opcode, std::uint16_t a_count, const std::uint32_t* a_operands)
    {
        switch (a_opcode) {
        case kOpExtInstImport:
        case kOpName:
        case kOpMemberName:
            ReadName(a_ids, a_opcode, a_count, a_operands);
            break;
        case kOpMemberDecorate:
        case kOpDecorate:
            ReadDecoration(a_ids, a_opcode, a_count, a_operands);
            break;
        case kOpTypeImage:
        case kOpTypeSampler:
        case kOpTypeSampledImage:
        case kOpTypeArray:
        case kOpTypeRuntimeArray:
        case kOpTypePointer:
        case kOpVariable:
            ReadType(a_ids, a_opcode, a_operands);
            break;
        default:
            break;
        }
    }

    void ReadInput(const Id& a_variable, std::vector<ShaderReflection::Input>& a_inputs)
    {
        constexpr std::string_view kPrefix = "in.var.";
        if (a_variable.builtIn || a_variable.location == kNone || !a_variable.name.starts_with(kPrefix))
            return;
        std::string semantic = a_variable.name.substr(kPrefix.size());
        std::size_t digits = semantic.size();
        while (digits > 0 && std::isdigit(static_cast<unsigned char>(semantic[digits - 1])))
            --digits;
        const std::uint32_t index = digits < semantic.size() ? static_cast<std::uint32_t>(std::stoul(semantic.substr(digits))) : 0;
        semantic.resize(digits);
        a_inputs.push_back({ std::move(semantic), index, a_variable.location });
    }

    // Read whether the code uses them or not, since the layout is the declaration's.
    void ReadBlockMembers(const std::vector<Id>& a_ids, const Id& a_variable, std::vector<ShaderReflection::BlockMember>& a_blockMembers)
    {
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        const Id* pointer = at(a_variable.type);
        if (const Id* block = pointer ? at(pointer->type) : nullptr) {
            for (std::size_t m = 0; m < block->memberNames.size(); ++m)
                if (!block->memberNames[m].empty() && m < block->memberOffsets.size() && block->memberOffsets[m] != kNone)
                    a_blockMembers.push_back({ a_variable.name, block->memberNames[m], block->memberOffsets[m] });
        }
    }

    ShaderReflection::BindingKind KindOf(const std::vector<Id>& a_ids, const Id& a_variable)
    {
        using BindingKind = ShaderReflection::BindingKind;
        const auto at = [&](std::uint32_t a_id) { return At(a_ids, a_id); };
        auto elementOpcode = [&](std::uint32_t a_pointer) -> std::uint16_t {
            const Id* pointer = at(a_pointer);
            const Id* type = pointer ? at(pointer->type) : nullptr;
            while (type && (type->opcode == kOpTypeArray || type->opcode == kOpTypeRuntimeArray))
                type = at(type->type);
            return type ? type->opcode : 0;
        };
        BindingKind kind = BindingKind::Other;
        if (a_variable.storage == kStorageUniform)
            kind = BindingKind::ConstantBuffer;
        else if (a_variable.storage == kStorageStorageBuffer)
            kind = BindingKind::StorageBuffer;
        else if (a_variable.storage == kStorageUniformConstant) {
            const auto opcode = elementOpcode(a_variable.type);
            kind = opcode == kOpTypeSampler ? BindingKind::Sampler : (opcode == kOpTypeImage ? BindingKind::Texture : BindingKind::Other);
        }
        return kind;
    }
}

bool ShaderReflection::Parse(std::span<const std::byte> a_spirv, const DxilBindingLayout& a_dxilLayout)
{
    // A DXIL container is read through DXC.
    if (IsDxil(a_spirv))
        return ReflectDxil(a_spirv, *this, a_dxilLayout);
    inputs.clear();
    bindings.clear();
    blockMembers.clear();
    outputLocations = 0;
    if (a_spirv.size() < kHeaderWords * 4 || a_spirv.size() % 4 != 0)
        return false;
    std::vector<std::uint32_t> words(a_spirv.size() / 4);
    std::memcpy(words.data(), a_spirv.data(), a_spirv.size());
    if (words[0] != kMagic)
        return false;
    std::vector<Id> ids(words[3]);  // header: id bound
    bool inFunction = false;

    for (std::size_t offset = kHeaderWords; offset < words.size();) {
        const std::uint16_t count = static_cast<std::uint16_t>(words[offset] >> 16);
        const std::uint16_t opcode = static_cast<std::uint16_t>(words[offset] & 0xFFFF);
        if (count == 0 || offset + count > words.size())
            return false;
        const std::uint32_t* operands = &words[offset + 1];
        MarkReferenced(ids, opcode, count, operands, inFunction);
        ReadInstruction(ids, opcode, count, operands);
        offset += count;
    }

    for (const auto& id : ids) {
        if (id.opcode != kOpVariable)
            continue;
        if (id.storage == kStorageInput) {
            ReadInput(id, inputs);
            continue;
        }
        if (id.storage == kStorageOutput) {
            if (!id.builtIn && id.location < 32)
                outputLocations |= 1u << id.location;
            continue;
        }
        if (id.storage == kStorageUniform && !id.name.empty())
            ReadBlockMembers(ids, id, blockMembers);
        if (id.binding == kNone || !id.referenced)
            continue;
        bindings.push_back({ id.set, id.binding, KindOf(ids, id) });
    }
    return true;
}

bool IsDxil(std::span<const std::byte> a_binary)
{
    return a_binary.size() >= 32 && std::memcmp(a_binary.data(), "DXBC", 4) == 0;
}

#if !defined(ORG_MODULE_SERVICES_DXIL_REFLECTION)
// Built without DXC or off Windows: DXIL cannot be read.
bool ReflectDxil(std::span<const std::byte>, ShaderReflection& a_out, const DxilBindingLayout&)
{
    a_out.inputs.clear();
    a_out.bindings.clear();
    a_out.blockMembers.clear();
    a_out.outputLocations = 0;
    return false;
}

DxilFragmentFacts DxilFragment(std::span<const std::byte>)
{
    return {};
}

std::string DisassembleDxil(std::span<const std::byte>)
{
    return {};
}
#endif

namespace {

// Reads the LLVM types in a disassembly, for their sizes.
class LlvmTypes {
public:
    // One "%name = type { ... }" line, name with its %.
    void Define(std::string_view a_name, std::string_view a_body) { m_structs.emplace(a_name, a_body); }

    // The "target datalayout" line: without native 16-bit types, the small types are stored 32 bits apart.
    void DataLayout(std::string_view a_line)
    {
        m_align8 = a_line.find("-i8:32") != std::string_view::npos ? 4 : 1;
        m_align16 = a_line.find("-i16:32") != std::string_view::npos ? 4 : 2;
    }

    // The bytes of the type a_text starts with. A type it does not know counts as nothing.
    uint64_t Size(std::string_view a_text)
    {
        m_text = a_text;
        const Layout layout = Read(0);
        return AlignUp(layout.size, layout.align);
    }

private:
    struct Layout {
        uint64_t size = 0;
        uint64_t align = 1;
    };
    static constexpr int kMaxDepth = 32;

    static uint64_t AlignUp(uint64_t a_value, uint64_t a_align) { return (a_value + a_align - 1) / a_align * a_align; }

    void Skip()
    {
        while (!m_text.empty() && (m_text.front() == ' ' || m_text.front() == ','))
            m_text.remove_prefix(1);
    }
    bool Take(std::string_view a_token)
    {
        Skip();
        if (!m_text.starts_with(a_token))
            return false;
        m_text.remove_prefix(a_token.size());
        return true;
    }
    uint64_t Number()
    {
        Skip();
        uint64_t value = 0;
        while (!m_text.empty() && m_text.front() >= '0' && m_text.front() <= '9') {
            value = value * 10 + static_cast<uint64_t>(m_text.front() - '0');
            m_text.remove_prefix(1);
        }
        return value;
    }

    Layout Read(int a_depth)
    {
        Layout layout = ReadValue(a_depth);
        while (!m_text.empty() && m_text.front() == '*') {
            m_text.remove_prefix(1);
            layout = { 4, 4 };
        }
        return layout;
    }

    Layout ReadValue(int a_depth)
    {
        if (a_depth > kMaxDepth)
            return {};
        // [N x T] and <N x T>
        for (const auto& [open, close] : { std::pair{ "[", "]" }, std::pair{ "<", ">" } }) {
            if (!Take(open))
                continue;
            const uint64_t count = Number();
            Take("x");
            const Layout element = Read(a_depth + 1);
            Take(close);
            return { count * AlignUp(element.size, element.align), element.align };
        }
        if (Take("{")) {
            Layout layout;
            while (!m_text.empty() && !Take("}")) {
                const size_t before = m_text.size();
                const Layout member = Read(a_depth + 1);
                if (m_text.size() == before)
                    return layout;  // not a type
                layout.size = AlignUp(layout.size, member.align) + member.size;
                layout.align = std::max(layout.align, member.align);
            }
            layout.size = AlignUp(layout.size, layout.align);
            return layout;
        }
        if (Take("%")) {
            const size_t end = NameEnd(m_text);
            const auto found = m_structs.find("%" + std::string(m_text.substr(0, end)));
            m_text.remove_prefix(end);
            if (found == m_structs.end())
                return {};
            const std::string_view rest = std::exchange(m_text, found->second);
            const Layout layout = Read(a_depth + 1);
            m_text = rest;
            return layout;
        }
        const std::pair<std::string_view, Layout> scalars[] = { { "i64", { 8, 8 } }, { "i32", { 4, 4 } }, { "i16", { 2, m_align16 } }, { "i8", { 1, m_align8 } },
            { "i1", { 4, 4 } }, { "float", { 4, 4 } }, { "half", { 2, m_align16 } }, { "double", { 8, 8 } } };
        for (const auto& [name, layout] : scalars) {
            if (Take(name))
                return layout;
        }
        return {};
    }

public:
    // Where the name after a % or @ ends: a quoted name at its closing quote.
    static size_t NameEnd(std::string_view a_text)
    {
        if (a_text.starts_with('"')) {
            const size_t quote = a_text.find('"', 1);
            return quote == std::string_view::npos ? a_text.size() : quote + 1;
        }
        const size_t end = a_text.find_first_of(" ,*]>})(=");
        return end == std::string_view::npos ? a_text.size() : end;
    }

private:
    std::unordered_map<std::string, std::string> m_structs;
    std::string_view m_text;
    uint64_t m_align8 = 1, m_align16 = 2;
};

}

DxilLocalArrays LocalArraysInDisassembly(std::string_view a_text)
{
    constexpr std::string_view kAlloca = " = alloca ", kType = " = type ";
    DxilLocalArrays arrays;
    LlvmTypes types;
    std::string_view function;
    uint64_t bytes = 0;
    const auto endFunction = [&] {
        arrays.bytes += bytes;
        if (bytes > arrays.largestBytes) {
            arrays.largestBytes = bytes;
            arrays.largestFunction = function;
        }
        bytes = 0;
    };
    // The types are defined before the first function that uses them.
    for (size_t position = 0; position < a_text.size();) {
        const size_t end = std::min(a_text.find('\n', position), a_text.size());
        const std::string_view line = a_text.substr(position, end - position);
        position = end + 1;
        if (line.starts_with("  %")) {
            if (const size_t at = line.find(kAlloca); at != std::string_view::npos)
                bytes += types.Size(line.substr(at + kAlloca.size()));
        } else if (line.starts_with('%')) {
            if (const size_t at = line.find(kType); at != std::string_view::npos)
                types.Define(line.substr(0, at), line.substr(at + kType.size()));
        } else if (line.starts_with("target datalayout")) {
            types.DataLayout(line);
        } else if (line.starts_with("define ")) {
            endFunction();
            const size_t at = line.find('@');
            function = at == std::string_view::npos ? std::string_view{} : line.substr(at + 1);
            function = function.substr(0, LlvmTypes::NameEnd(function));
            if (function.size() > 1 && function.starts_with('"'))
                function = function.substr(1, function.size() - 2);
        }
    }
    endFunction();
    return arrays;
}

std::optional<DxilLocalArrays> MeasureDxilLocalArrays(std::span<const std::byte> a_dxil)
{
    const std::string text = DisassembleDxil(a_dxil);
    if (text.empty())
        return std::nullopt;
    return LocalArraysInDisassembly(text);
}

std::string ComputeLocalArrayWarning(std::span<const std::byte> a_dxil, std::string_view a_shader, std::string_view a_entry) noexcept
{
    try {
        const auto arrays = MeasureDxilLocalArrays(a_dxil);
        if (!arrays || arrays->bytes <= kComputeLocalArrayWarningBytes)
            return {};
        return "Compute shader " + std::string(a_shader) + ", entry " + std::string(a_entry) + ": its local arrays take " + std::to_string(arrays->bytes) +
               " bytes for each thread, over the limit of " + std::to_string(kComputeLocalArrayWarningBytes) +
               ". Some drivers remove the device when such a pipeline is bound (kComputeLocalArrayWarningBytes in ORGModuleServices/ShaderReflection.h). "
               "Make the arrays smaller, or keep fewer of them alive at once.";
    } catch (...) {
        return {};  // Out of memory. The compile itself is good.
    }
}

}
