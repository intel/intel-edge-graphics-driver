// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2023 Intel Corporation
 */

#ifndef _CMN_REG_DEFS_H_
#define _CMN_REG_DEFS_H_

#include "oal_compat.h"

/*
 * Fixed-width REG_* helpers: the single canonical definition for all
 * platforms (PTL, TGL, ...), so no platform header needs its own copy
 * and no include order can leave two different bodies in the same TU.
 */
#ifndef REG_GENMASK
#define REG_GENMASK(high, low) GENMASK_U32(high, low)
#endif
#ifndef REG_GENMASK64
#define REG_GENMASK64(high, low) GENMASK_U64(high, low)
#endif
#ifndef REG_GENMASK16
#define REG_GENMASK16(high, low) GENMASK_U16(high, low)
#endif
#ifndef REG_GENMASK8
#define REG_GENMASK8(high, low) GENMASK_U8(high, low)
#endif

#ifndef REG_BIT
#define REG_BIT(n) BIT_U32(n)
#endif
#ifndef REG_BIT64
#define REG_BIT64(n) BIT_U64(n)
#endif
#ifndef REG_BIT16
#define REG_BIT16(n) BIT_U16(n)
#endif
#ifndef REG_BIT8
#define REG_BIT8(n) ((u8)(1U << (n)))
#endif

/*
 * Local integer constant expression version of is_power_of_2().
 */
#ifndef IS_POWER_OF_2
#define IS_POWER_OF_2(__x) ((__x) && (((__x) & ((__x) - 1)) == 0))
#endif

/**
 * REG_FIELD_PREP() - Prepare a u32 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP() to generate an integer constant expression, force
 * u32 and for consistency with REG_FIELD_GET(), REG_BIT() and REG_GENMASK().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#ifndef REG_FIELD_PREP
#define REG_FIELD_PREP(__mask, __val)                                                                                  \
	((u32)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                           \
		   BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U32_MAX) +       \
		   BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                             \
		   BUILD_BUG_ON_ZERO(                                                                                          \
			   __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))
#endif

/**
 * REG_FIELD_PREP8() - Prepare a u8 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP() to generate an integer constant expression, force
 * u8 and for consistency with REG_FIELD_GET8(), REG_BIT8() and REG_GENMASK8().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#ifndef REG_FIELD_PREP8
#define REG_FIELD_PREP8(__mask, __val)                                                                                 \
	((u8)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                            \
		  BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U8_MAX) +         \
		  BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                              \
		  BUILD_BUG_ON_ZERO(                                                                                           \
			  __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))
#endif

/**
 * REG_FIELD_GET() - Extract a u32 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to extract the bitfield value from
 *
 * Local copy: extract the u32 bitfield value defined by @__mask from @__val.
 * Uses __builtin_ctz() directly; no dependency on linux/bitfield.h.
 *
 * @return: Masked and shifted value of the field defined by @__mask in @__val.
 */
#ifndef REG_FIELD_GET
#define REG_FIELD_GET(__mask, __val) ((u32)(((__val) & (__mask)) >> __builtin_ctz(__mask)))
#endif /* REG_FIELD_GET */

/**
 * REG_FIELD_GET64() - Extract a u64 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to extract the bitfield value from
 *
 * Local copy: extract the u64 bitfield value defined by @__mask from @__val.
 * Uses __builtin_ctz() directly; no dependency on linux/bitfield.h.
 *
 * @return: Masked and shifted value of the field defined by @__mask in @__val.
 */
#ifndef REG_FIELD_GET64
#define REG_FIELD_GET64(__mask, __val) ((u64)(((__val) & (__mask)) >> __builtin_ctz(__mask)))
#endif

/**
 * REG_FIELD_PREP16() - Prepare a u16 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP16() to generate an integer constant
 * expression, force u16 and for consistency with
 * REG_FIELD_GET16(), REG_BIT16() and REG_GENMASK16().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#ifndef REG_FIELD_PREP16
#define REG_FIELD_PREP16(__mask, __val)                                                                                \
	((u16)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                           \
		   BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U16_MAX) +       \
		   BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                             \
		   BUILD_BUG_ON_ZERO(                                                                                          \
			   __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))
#endif

#define _PICK_EVEN(__index, __a, __b) ((__a) + ((__index) * ((__b) - (__a))))
#define _PICK_EVEN_2RANGES(__index, __c_index, __a, __b, __c, __d)                                                     \
	(BUILD_BUG_ON_ZERO(!__is_constexpr(__c_index)) +                                                                   \
	 ((__index) < (__c_index) ? _PICK_EVEN(__index, __a, __b) : _PICK_EVEN((__index) - (__c_index), __c, __d)))

/**
 * XE_REG_ADDR_MAX - The upper limit on MMIO register address
 *
 * This macro specifies the upper limit (not inclusive) on MMIO register offset
 * supported by struct xe_reg and functions based on struct xe_mmio.
 *
 * Currently this is defined as 4 MiB.
 */
#define XE_REG_ADDR_MAX	SZ_4M

/**
 * struct xe_reg - Register definition
 *
 * Register definition to be used by the individual register. Although the same
 * definition is used for xe_reg and xe_reg_mcr, they use different internal
 * APIs for accesses.
 */
struct xe_reg {
	union {
		struct {
			/** @addr: address */
			u32 addr:const_ilog2(XE_REG_ADDR_MAX); /* NOLINT(misc-redundant-expression) */
			/**
			 * @masked: register is "masked", with upper 16bits used
			 * to identify the bits that are updated on the lower
			 * bits
			 */
			u32 masked:1;
			/**
			 * @mcr: register is multicast/replicated in the
			 * hardware and needs special handling. Any register
			 * with this set should also use a type of xe_reg_mcr_t.
			 * It's only here so the few places that deal with MCR
			 * registers specially (xe_sr.c) and tests using the raw
			 * value can inspect it.
			 */
			u32 mcr:1;
			/**
			 * @vf: register is accessible from the Virtual Function.
			 */
			u32 vf:1;
		};
		/** @raw: Raw value with both address and options */
		u32 raw;
	};
};
static_assert(sizeof(struct xe_reg) == sizeof(u32));

/**
 * struct xe_reg_mcr - MCR register definition
 *
 * MCR register is the same as a regular register, but uses another type since
 * the internal API used for accessing them is different: it's never correct to
 * use regular MMIO access.
 */
struct xe_reg_mcr {
	/** @__reg: The register */
	struct xe_reg __reg;
};


/**
 * XE_REG_OPTION_MASKED - Register is "masked", with upper 16 bits marking the
 * written bits on the lower 16 bits.
 *
 * It only applies to registers explicitly marked in bspec with
 * "Access: Masked". Registers with this option can have write operations to
 * specific lower bits by setting the corresponding upper bits. Other bits will
 * not be affected. This allows register writes without needing a RMW cycle and
 * without caching in software the register value.
 *
 * Example: a write with value 0x00010001 will set bit 0 and all other bits
 * retain their previous values.
 *
 * To be used with XE_REG(). XE_REG_MCR() and XE_REG_INITIALIZER()
 */
#define XE_REG_OPTION_MASKED		.masked = 1

/**
 * XE_REG_OPTION_VF - Register is "VF" accessible.
 *
 * To be used with XE_REG() and XE_REG_INITIALIZER().
 */
#define XE_REG_OPTION_VF		.vf = 1

/**
 * XE_REG_INITIALIZER - Initializer for xe_reg_t.
 * @r_: Register offset
 * @...: Additional options like access mode. See struct xe_reg for available
 *       options.
 *
 * Register field is mandatory, and additional options may be passed as
 * arguments. Usually ``XE_REG()`` should be preferred since it creates an
 * object of the right type. However when initializing static const storage,
 * where a compound statement is not allowed, this can be used instead.
 */
#define XE_REG_INITIALIZER(r_, ...)    { .addr = r_, __VA_ARGS__ }


/**
 * XE_REG - Create a struct xe_reg from offset and additional flags
 * @r_: Register offset
 * @...: Additional options like access mode. See struct xe_reg for available
 *       options.
 */
#define XE_REG(r_, ...)		((const struct xe_reg)XE_REG_INITIALIZER(r_, ##__VA_ARGS__))

/**
 * XE_REG_MCR - Create a struct xe_reg_mcr from offset and additional flags
 * @r_: Register offset
 * @...: Additional options like access mode. See struct xe_reg for available
 *       options.
 */
#define XE_REG_MCR(r_, ...)	((const struct xe_reg_mcr){					\
				 .__reg = XE_REG_INITIALIZER(r_, ##__VA_ARGS__, .mcr = 1)	\
				 })

static inline bool xe_reg_is_valid(struct xe_reg r)
{
	return r.addr;
}

#endif
