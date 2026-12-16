// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <type_traits>

namespace Common {

namespace Detail {
/// Converts to any member type; only named in unevaluated braced initializers.
struct AnyField {
    template <typename T>
    operator T() const; // Never defined
};

template <typename T, typename... Fields>
consteval std::size_t AggregateFieldCount() {
    if constexpr (requires { T{Fields{}..., AnyField{}}; }) {
        return AggregateFieldCount<T, Fields..., AnyField>();
    } else {
        return sizeof...(Fields);
    }
}
} // namespace Detail

/// The number of direct members of an aggregate, on every compiler and ABI: how many initializers
/// its braced initialization takes. Unlike sizeof, a member added in padding changes it. A member
/// that is itself an aggregate counts once. Limits, none of which the structs it checks have: a
/// C-array member counts its elements (brace elision), a base class counts as one more, and a
/// reference member stops the count.
template <typename T>
    requires(std::is_aggregate_v<T> && !std::is_array_v<T>)
inline constexpr std::size_t AggregateFieldCount = Detail::AggregateFieldCount<T>();

} // namespace Common
