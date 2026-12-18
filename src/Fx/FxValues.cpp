#include <ORGModuleServices/Fx/FxParser.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace org::services::fx {
namespace {
// How a component is stored, as FX11's ETemplateVarType: a bool is a 32-bit ~0u/0, an int or uint a 32-bit int.
enum class Store : std::uint8_t {
    None,
    Float,
    Int,
    Bool,
};

Store StoreOf(const Type& a_type) {
    if (a_type.cls != TypeClass::Numeric) {
        return Store::None;
    }
    switch (a_type.scalar) {
    case Scalar::Bool:
        return Store::Bool;
    case Scalar::Int:
    case Scalar::Uint:
    case Scalar::Min16Int:
    case Scalar::Min12Int:
    case Scalar::Min16Uint:
        return Store::Int;
    case Scalar::Float:
    case Scalar::Half:
    case Scalar::Min16Float:
    case Scalar::Min10Float:
        return Store::Float;
    default:
        return Store::None;  // doubles: FX11 has no typed access to them either
    }
}

// A vector type names its width ("float1", "float4"); a scalar does not ("float").
bool IsVectorType(const Type& a_type) {
    if (a_type.cls != TypeClass::Numeric || a_type.matrix) {
        return false;
    }
    return a_type.cols > 1 || (!a_type.name.empty() && std::isdigit(static_cast<unsigned char>(a_type.name.back())) != 0);
}

// CopyScalarValue's conversions, from a float, an int or a bool to a stored component.
void Write(std::uint8_t* a_dest, Store a_store, float a_value) {
    switch (a_store) {
    case Store::Float:
        std::memcpy(a_dest, &a_value, 4);
        break;
    case Store::Int:
        {
            const int v = static_cast<int>(a_value);
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::Bool:
        {
            const int v = a_value != 0.0f ? -1 : 0;
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::None:
        break;
    }
}

void Write(std::uint8_t* a_dest, Store a_store, int a_value) {
    switch (a_store) {
    case Store::Float:
        {
            const float v = static_cast<float>(a_value);
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::Int:
        std::memcpy(a_dest, &a_value, 4);
        break;
    case Store::Bool:
        {
            const int v = a_value != 0 ? -1 : 0;
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::None:
        break;
    }
}

void Write(std::uint8_t* a_dest, Store a_store, bool a_value) {
    switch (a_store) {
    case Store::Float:
        {
            const float v = a_value ? 1.0f : 0.0f;
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::Int:
        {
            const int v = a_value ? 1 : 0;
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::Bool:
        {
            const int v = a_value ? -1 : 0;
            std::memcpy(a_dest, &v, 4);
            break;
        }
    case Store::None:
        break;
    }
}

float ReadFloat(const std::uint8_t* a_source, Store a_store) {
    float f = 0.0f;
    int i = 0;
    switch (a_store) {
    case Store::Float:
        std::memcpy(&f, a_source, 4);
        return f;
    case Store::Int:
        std::memcpy(&i, a_source, 4);
        return static_cast<float>(i);
    case Store::Bool:
        std::memcpy(&i, a_source, 4);
        return i != 0 ? 1.0f : 0.0f;
    case Store::None:
        break;
    }
    return 0.0f;
}

int ReadInt(const std::uint8_t* a_source, Store a_store) {
    float f = 0.0f;
    int i = 0;
    switch (a_store) {
    case Store::Float:
        std::memcpy(&f, a_source, 4);
        return static_cast<int>(f);
    case Store::Int:
        std::memcpy(&i, a_source, 4);
        return i;
    case Store::Bool:
        std::memcpy(&i, a_source, 4);
        return i != 0 ? 1 : 0;
    case Store::None:
        break;
    }
    return 0;
}
}  // namespace

Values::Values(std::shared_ptr<const EffectDesc> a_fx) : fx(std::move(a_fx)) {
    buffers.push_back({ std::string(), BuildDefaultValues(*fx) });
    for (const auto& cb : fx->constantBuffers) {
        buffers.push_back({ cb.name, BuildDefaultValues(*fx, cb.name) });
    }
    bufferOf.assign(fx->variables.size(), kNone);
    for (std::size_t i = 0; i < fx->variables.size(); ++i) {
        const auto& v = fx->variables[i];
        if (v.bufferOffset < 0 || v.modifiers.isStatic) {
            continue;
        }
        for (std::size_t b = 0; b < buffers.size(); ++b) {
            if (buffers[b].name == v.cbuffer) {
                if (static_cast<std::size_t>(v.bufferOffset) + v.bufferSize <= buffers[b].bytes.size()) {
                    bufferOf[i] = static_cast<std::uint32_t>(b);
                }
                break;
            }
        }
    }
}

ValueRef Values::Find(std::string_view a_name) {
    for (std::size_t i = 0; i < fx->variables.size(); ++i) {
        if (bufferOf[i] != kNone && fx->variables[i].name == a_name) {
            return ValueRef(this, static_cast<std::uint32_t>(i));
        }
    }
    return {};
}

std::span<const std::uint8_t> Values::Bytes(std::string_view a_cbuffer) const {
    for (const auto& b : buffers) {
        if (b.name == a_cbuffer) {
            return b.bytes;
        }
    }
    return {};
}

const Variable& ValueRef::Desc() const {
    return values->fx->variables[variable];
}

std::uint8_t* ValueRef::Bytes() const {
    const auto& v = Desc();
    return values->buffers[values->bufferOf[variable]].bytes.data() + v.bufferOffset;
}

bool ValueRef::IsScalar() const {
    if (!IsValid()) {
        return false;
    }
    const auto& t = Desc().type;
    return StoreOf(t) != Store::None && !t.matrix && !IsVectorType(t);
}

bool ValueRef::IsVector() const {
    return IsValid() && StoreOf(Desc().type) != Store::None && IsVectorType(Desc().type);
}

bool ValueRef::SetFloat(float a_value) const {
    if (!IsScalar()) {
        return false;
    }
    Write(Bytes(), StoreOf(Desc().type), a_value);
    return true;
}

bool ValueRef::SetInt(int a_value) const {
    if (!IsScalar()) {
        return false;
    }
    Write(Bytes(), StoreOf(Desc().type), a_value);
    return true;
}

bool ValueRef::SetBool(bool a_value) const {
    if (!IsScalar()) {
        return false;
    }
    Write(Bytes(), StoreOf(Desc().type), a_value);
    return true;
}

bool ValueRef::GetFloat(float& a_value) const {
    if (!IsScalar()) {
        return false;
    }
    a_value = ReadFloat(Bytes(), StoreOf(Desc().type));
    return true;
}

bool ValueRef::GetInt(int& a_value) const {
    if (!IsScalar()) {
        return false;
    }
    a_value = ReadInt(Bytes(), StoreOf(Desc().type));
    return true;
}

bool ValueRef::GetBool(bool& a_value) const {
    if (!IsScalar()) {
        return false;
    }
    a_value = ReadInt(Bytes(), StoreOf(Desc().type)) != 0;
    return true;
}

bool ValueRef::SetFloatVector(const float* a_values) const {
    if (!IsVector() || !a_values) {
        return false;
    }
    const auto store = StoreOf(Desc().type);
    auto* bytes = Bytes();
    for (std::uint32_t c = 0; c < Desc().type.cols; ++c) {
        Write(bytes + c * 4u, store, a_values[c]);
    }
    return true;
}

bool ValueRef::GetFloatVector(float* a_values) const {
    if (!IsVector() || !a_values) {
        return false;
    }
    const auto store = StoreOf(Desc().type);
    const auto* bytes = Bytes();
    for (std::uint32_t c = 0; c < Desc().type.cols; ++c) {
        a_values[c] = ReadFloat(bytes + c * 4u, store);
    }
    return true;
}

bool ValueRef::SetRawValue(const void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const {
    if (!IsValid() || (a_count && !a_data) || a_offset > Desc().bufferSize) {
        return false;
    }
    const std::uint32_t fits = (std::min)(a_count, Desc().bufferSize - a_offset);
    if (fits) {
        std::memcpy(Bytes() + a_offset, a_data, fits);
    }
    return fits == a_count;
}

bool ValueRef::GetRawValue(void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const {
    if (!IsValid() || (a_count && !a_data) || a_offset > Desc().bufferSize || a_count > Desc().bufferSize - a_offset) {
        return false;
    }
    if (a_count) {
        std::memcpy(a_data, Bytes() + a_offset, a_count);
    }
    return true;
}
}  // namespace org::services::fx
