#pragma once

#include <type_traits>

// `.ext_ram.bss` is zero-filled after PSRAM comes up and is not on the C++
// constructor list. Zero-fill is a live object only when copy and destruction
// are trivial. std::string is not: move-assign calls _M_set_length, which
// stores the terminating NUL through the data pointer, and that pointer is
// null on a zeroed object (StoreProhibited at 0).
namespace ext_ram_bss {

template <typename T>
constexpr bool IsSafe()
{
    return std::is_trivially_copyable<T>::value && std::is_trivially_destructible<T>::value;
}

}  // namespace ext_ram_bss

// Put this on the next line after every EXT_RAM_BSS_ATTR object.
#define FOLLOUP_EXT_RAM_BSS_CHECK(var)                                                       \
    static_assert(::ext_ram_bss::IsSafe<                                                     \
                      std::remove_cv_t<std::remove_reference_t<decltype(var)>>>(),           \
                  "EXT_RAM_BSS_ATTR skips constructors; " #var                               \
                  " must be trivially copyable and trivially destructible")
