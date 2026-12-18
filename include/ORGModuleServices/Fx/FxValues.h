#pragma once

// An effect's uniform values: what FX11 keeps in its constant buffers, without FX11. Each constant buffer ($Globals, then each
// cbuffer) is one byte image in FXC's packing, filled from BuildDefaultValues, so a pass's region is a copy of these bytes.
// The typed accessors convert as FX11's do (EffectVariable.inl, CopyScalarValue): a bool is stored as ~0u or 0, a float set
// into an int truncates, and a vector access reads or writes as many components as the type has. std only.

#include <ORGModuleServices/Fx/FxModel.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace org::services::fx {

class Values;

/**
 * @brief One laid-out uniform of a Values: a non-static numeric or struct global with an offset in its constant buffer.
 * Default-constructed, it names nothing: IsValid is false and every call fails, as FX11's invalid variable does.
 * It stays valid while its Values lives.
 */
class ValueRef {
public:
    ValueRef() = default;

    bool IsValid() const { return values != nullptr; }
    explicit operator bool() const { return IsValid(); }

    /** @brief A scalar or an array of scalars, as FX11's AsScalar. The calls below on it read or write element 0. */
    bool IsScalar() const;
    /** @brief A vector or an array of vectors, as FX11's AsVector. */
    bool IsVector() const;

    bool SetFloat(float a_value) const;
    bool SetInt(int a_value) const;
    bool SetBool(bool a_value) const;
    bool GetFloat(float& a_value) const;
    bool GetInt(int& a_value) const;
    bool GetBool(bool& a_value) const;

    /** @brief Writes the type's components (2 for a float2) from a_values, converted to its scalar type. */
    bool SetFloatVector(const float* a_values) const;
    /** @brief Reads the type's components into a_values, converted to float. */
    bool GetFloatVector(float* a_values) const;

    /**
     * @brief Copies bytes into the variable at a_offset. Bytes past its end are dropped and the call returns false: FX11's
     * release build has no bound and writes them into the next variables, which a host sizing a write for a wider declaration
     * than the preset's never meant.
     */
    bool SetRawValue(const void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const;
    bool GetRawValue(void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const;

    /** @brief The variable's declaration in the model. */
    const Variable& Desc() const;

private:
    friend class Values;
    ValueRef(Values* a_values, std::uint32_t a_variable) : values(a_values), variable(a_variable) {}

    std::uint8_t* Bytes() const;

    Values* values = nullptr;
    std::uint32_t variable = 0;
};

class Values {
public:
    /** @brief A constant buffer's bytes; name is empty for $Globals. */
    struct Buffer {
        std::string name;
        std::vector<std::uint8_t> bytes;
    };

    /** @brief The model's constant buffers at their default values. Keeps the model. */
    explicit Values(std::shared_ptr<const EffectDesc> a_fx);

    Values(const Values&) = delete;
    Values& operator=(const Values&) = delete;

    /** @brief The laid-out uniform of that name; an invalid ref when there is none (a static, a resource, a string, a typo). */
    ValueRef Find(std::string_view a_name);

    /** @brief A constant buffer's bytes by name ("" for $Globals); empty when the effect has no such buffer. */
    std::span<const std::uint8_t> Bytes(std::string_view a_cbuffer) const;

    const std::vector<Buffer>& Buffers() const { return buffers; }
    const EffectDesc& Desc() const { return *fx; }
    const std::shared_ptr<const EffectDesc>& DescPtr() const { return fx; }

private:
    friend class ValueRef;

    std::shared_ptr<const EffectDesc> fx;
    std::vector<Buffer> buffers;
    // Per variable of the model: the index of its buffer, or kNone when it has no bytes here.
    std::vector<std::uint32_t> bufferOf;
    static constexpr std::uint32_t kNone = ~0u;
};
}  // namespace org::services::fx
