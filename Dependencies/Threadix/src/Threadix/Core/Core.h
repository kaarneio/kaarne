// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#pragma once

/* used to replace verbose [[maybe_unused]] */
#ifndef _UNUSED
#define _UNUSED [[maybe_unused]] //NOLINT
#endif

#ifndef _INLINE
#define _INLINE inline
#endif

#ifndef _NODISCARD
#define _NODISCARD [[nodiscard]]
#endif

#ifdef BIT
#undef BIT
#endif

#ifdef HAS_BIT
#undef HAS_BIT
#endif
#define BIT(x) (1 << (x))
#define HAS_BIT(x, bits) (((x) & (bits)) != 0)


#include <cstdint>
#include <cstddef>
#include <memory>

typedef uint16_t uint16;
typedef int16_t int16;

typedef int32_t int32;
typedef uint32_t uint32;

typedef int64_t int64;
typedef uint64_t uint64;

typedef uint8_t uint8;

using byte = uint8;
using byte_ptr = byte*;

typedef std::size_t sizet;

namespace Threadix {

	/* True when any of `bits` is set in `i`. */
	constexpr bool has_bits(uint8 i, uint32 bits) {

		return (i & bits) != 0;
	}

	//TODO classes...
	template<typename T>
	using Unique = std::unique_ptr<T>;

	template<typename T>
	using Ref = std::shared_ptr<T>;

	template<typename T>
	using Weak = std::weak_ptr<T>;

	template<typename T, typename ... Args>
	constexpr Unique<T> make_unique(Args &&... args) {
		return std::make_unique<T>(std::forward<Args>(args)...);
	}

	template<typename T, typename ... Args>
	constexpr Ref<T> make_ref(Args &&... args) {
		return std::make_shared<T>(std::forward<Args>(args)...);
	}

}