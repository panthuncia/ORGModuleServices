#pragma once

// Compile-time checks that a constants struct has the same layout in C++ and in HLSL.
//
// Packed<T>() checks a plain struct, such as one in a header that shaders and C++ both include. MatchCbuffer checks a struct
// made from a field list, whose fields may have gaps where cbuffer packing makes them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <tuple>
#include <type_traits>
#include <utility>

namespace org::services::constant_layout {

// The bytes of T's HLSL counterpart, 0 for a type that has none. A host specialises it for its vector and matrix types,
// before the first check that uses them.
template<class T>
inline constexpr std::size_t kHlslBytes = 0;
template<>
inline constexpr std::size_t kHlslBytes<float> = 4;
template<>
inline constexpr std::size_t kHlslBytes<uint32_t> = 4;
template<>
inline constexpr std::size_t kHlslBytes<int32_t> = 4;

struct Field {
    std::size_t offset;
    std::size_t bytes;  // of one element
    std::size_t count;  // 0: not an array
};

template<class T>
consteval Field Of(std::size_t offset, std::size_t count) {
    static_assert(kHlslBytes<T> != 0 && kHlslBytes<T> == sizeof(T), "a constant field's type has no HLSL counterpart of its size");
    return { offset, sizeof(T), count };
}

// Whether every field lies where cbuffer packing puts it.
consteval bool MatchCbuffer(std::initializer_list<Field> fields, std::size_t structBytes) {
    std::size_t end = 0;
    for (const auto& field : fields) {
        // Arrays and matrices start on a row. Any other field moves on when it would cross one.
        const bool rows = field.count != 0 || field.bytes > 16;
        if (rows || end % 16 + field.bytes > 16) end = (end + 15) / 16 * 16;
        if (field.offset != end) return false;
        // An array's elements each start on a row, so only whole-row elements lie as C++ packs them.
        if (field.count != 0 && field.bytes % 16 != 0) return false;
        end += field.bytes * (field.count != 0 ? field.count : 1);
    }
    return (end + 15) / 16 * 16 == structBytes;
}

// Structured binding packs name the types of a struct's fields. Without them only MatchCbuffer is there.
#if defined(__cpp_structured_bindings) && __cpp_structured_bindings >= 202411L
#define ORG_SERVICES_HAS_PACKED_CHECK 1

namespace detail {

template<class T>
struct Elements {
    using Type = T;
    static constexpr std::size_t kCount = 0;
};
template<class T, std::size_t N>
struct Elements<T[N]> {
    using Type = T;
    static constexpr std::size_t kCount = N;
};
template<class T, std::size_t N>
struct Elements<std::array<T, N>> : Elements<T[N]> {};

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc++26-extensions"
#endif
// Never called: it only names the types of a struct's fields.
template<class T>
auto FieldTypes(T& value) {
    auto& [... fields] = value;
    return static_cast<std::tuple<std::type_identity<std::remove_cvref_t<decltype(fields)>>...>*>(nullptr);
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

}  // namespace detail

template<class T>
consteval bool Packed();

namespace detail {

// Moves end past a field, whose C++ and HLSL offsets must both be end.
template<class FieldType>
consteval bool Place(std::size_t& end) {
    using Element = typename Elements<FieldType>::Type;
    constexpr bool nested = kHlslBytes<Element> == 0;
    if constexpr (nested) {
        if constexpr (!std::is_class_v<Element> || !std::is_aggregate_v<Element>)
            return false;
        else if (sizeof(Element) % 16 != 0 || !Packed<Element>())
            return false;
    } else if (sizeof(Element) != kHlslBytes<Element>) {
        return false;
    }
    const bool rows = nested || Elements<FieldType>::kCount != 0 || sizeof(Element) > 16;
    if (rows && (end % 16 != 0 || sizeof(Element) % 16 != 0)) return false;
    if (end % alignof(FieldType) != 0 || (!rows && end % 16 + sizeof(Element) > 16)) return false;
    end += sizeof(FieldType);
    return true;
}

}  // namespace detail

// Whether a struct's fields lie at the same offsets in C++, in a cbuffer and in a struct loaded from a raw buffer: they follow
// each other without gaps, and none crosses a 16-byte row.
template<class T>
consteval bool Packed() {
    std::size_t end = 0;
    return [&]<class... FieldType>(std::tuple<std::type_identity<FieldType>...>*) {
        return (detail::Place<FieldType>(end) && ...);
    }(decltype(detail::FieldTypes(std::declval<T&>())){ nullptr });
}

#endif

}  // namespace org::services::constant_layout
