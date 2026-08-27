/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"

/* Global mmio_base for display register access */
static oal_iomem_t *g_display_mmio_base = NULL;

/**
 * hal_set_mmio_base() - Set the global MMIO base address for display registers.
 * @mmio_base: Virtual address returned by ioremap() for the display MMIO BAR.
 *
 * Must be called once during device probe before any hal_read_reg(),
 * hal_write_reg(), or hal_wait_*() function is used.  Calling any register
 * accessor before this is set is a programmer error and will trigger a
 * OAL_WARN_ON_ONCE splat.
 */
void hal_set_mmio_base(oal_iomem_t *mmio_base) { g_display_mmio_base = mmio_base; }

/**
 * hal_read_reg() - Read a 32-bit display MMIO register.
 * @offset: Register byte offset relative to the display MMIO base.
 * @value:  Output pointer; receives the register value.
 *
 * Caller must ensure hal_set_mmio_base() has been called during probe.
 */
void hal_read_reg(u32 offset, u32 *value)
{
	if (OAL_WARN_ON_ONCE(!g_display_mmio_base)) {
		*value = 0;
		return;
	}
	*value = mmio_read32(g_display_mmio_base, XE_REG(offset));
}

/**
 * hal_write_reg() - Write a 32-bit display MMIO register.
 * @offset: Register byte offset relative to the display MMIO base.
 * @value:  Value to write.
 *
 * Caller must ensure hal_set_mmio_base() has been called during probe.
 */
void hal_write_reg(u32 offset, u32 value)
{
	if (OAL_WARN_ON_ONCE(!g_display_mmio_base)) {
		return;
	}
	mmio_write32(g_display_mmio_base, XE_REG(offset), value);
}

/**
 * hal_rmw_reg() - Read-modify-write a 32-bit display MMIO register.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @clear_mask: Bitmask of bits to clear (applied first).
 * @set_mask:   Bitmask of bits to set (applied after clear).
 *
 * Reads the register, clears bits in @clear_mask, sets bits in @set_mask,
 * then writes the result back.  Not atomic — caller must ensure mutual
 * exclusion if concurrent access is possible.
 */
void hal_rmw_reg(u32 offset, u32 clear_mask, u32 set_mask)
{
	u32 val = 0;

	hal_read_reg(offset, &val);
	val &= ~clear_mask;
	val |= set_mask;
	hal_write_reg(offset, val);
}

/**
 * hal_wait_for_register() - Poll a register until a masked value matches, with
 *                            a two-phase fast/slow timeout.
 * @offset:          Register byte offset relative to the display MMIO base.
 * @mask:            Bitmask applied to the register value before comparison.
 * @value:           Expected value of (reg & mask) for success.
 * @fast_timeout_us: Duration of the fast-poll phase in microseconds;
 *                   sampled every 10 us using udelay.
 * @slow_timeout_ms: Duration of the slow-poll phase in milliseconds;
 *                   sampled every 1 ms using msleep.
 * @out_value:       If non-NULL, receives the last register value read
 *                   (useful for diagnostics on timeout).
 *
 * First busy-waits for up to @fast_timeout_us, then sleeps for up to
 * @slow_timeout_ms.  Stops as soon as (reg & @mask) == @value.
 *
 * Returns 0 on success, -ETIMEDOUT if the condition was not met within
 * the combined timeout.
 */
int hal_wait_for_register(u32 offset, u32 mask, u32 value, unsigned int fast_timeout_us, unsigned int slow_timeout_ms,
						  u32 *out_value)
{
	u32 reg_value = 0;
	int ret = 0;
	unsigned int phase = 0;
	unsigned int n = 0;
	unsigned int loops[2];

	loops[0] = DIV_ROUND_UP(fast_timeout_us, 10);
	loops[1] = slow_timeout_ms;

	/*
	 * Two-phase poll: phase 0 = fast (10 us busy-wait steps),
	 *                 phase 1 = slow (1 ms sleep steps).
	 * Both phases share the same read/compare body.
	 */
	for (phase = 0; phase < 2; phase++) {
		n = loops[phase];
		while (n--) {
			hal_read_reg(offset, &reg_value);

			if ((reg_value & mask) == value) {
				goto done;
			}

			if (phase == 0) {
				oal_udelay(10);
			} else {
				oal_msleep(1);
			}
		}
	}
	ret = -ETIMEDOUT;

done:
	if (out_value) {
		*out_value = reg_value;
	}
	return ret;
}

/**
 * hal_wait_ms() - Poll a register until a masked value matches, with a
 *                 millisecond-granularity timeout.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @mask:       Bitmask applied to the register value before comparison.
 * @value:      Expected value of (reg & mask) for success.
 * @timeout_ms: Maximum time to wait, in milliseconds.
 * @out_value:  If non-NULL, receives the last register value read.
 *
 * Convenience wrapper around hal_wait_for_register() with fast_timeout_us=2,
 * following the i915 intel_wait_for_register() convention.  Because the fast
 * phase uses 10 us steps, DIV_ROUND_UP(2, 10) == 1: the fast phase runs
 * exactly once.  If the condition is already met on that first read, the
 * function returns immediately with no delay; otherwise it pays a 10 us
 * udelay and then enters the @timeout_ms slow (1 ms sleep) phase.
 *
 * Returns 0 on success, -ETIMEDOUT if the condition was not met.
 */
int hal_wait_ms(u32 offset, u32 mask, u32 value, unsigned int timeout_ms, u32 *out_value)
{
	int ret = 0;

	ret = hal_wait_for_register(offset, mask, value, 2, timeout_ms, out_value);

	return ret;
}

/**
 * hal_wait_us() - Poll a register until a masked value matches, with a
 *                 microsecond-granularity timeout.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @mask:       Bitmask applied to the register value before comparison.
 * @value:      Expected value of (reg & mask) for success.
 * @timeout_us: Maximum time to wait, in microseconds.
 * @out_value:  If non-NULL, receives the last register value read.
 *
 * Convenience wrapper around hal_wait_for_register() using @timeout_us as
 * the fast phase only (no slow/sleep phase).  Use this when the expected
 * wait is short (< 1 ms) and sleeping would be inappropriate.
 *
 * Returns 0 on success, -ETIMEDOUT if the condition was not met.
 */
int hal_wait_us(u32 offset, u32 mask, u32 value, unsigned int timeout_us, u32 *out_value)
{
	int ret = 0;

	ret = hal_wait_for_register(offset, mask, value, timeout_us, 0, out_value);

	return ret;
}

/**
 * hal_poll_loops_from_timeout_us() - Convert a microsecond timeout to a 10 us
 *                                    poll loop count.
 * @timeout_us: Desired timeout in microseconds.
 *
 * Divides @timeout_us by 10 (rounding up) to get the number of iterations for
 * a loop that calls oal_udelay(10) each iteration.  Returns at least 1 so that
 * callers always perform at least one register read even for very small timeouts.
 *
 * Returns the loop iteration count (>= 1).
 */
static inline u32 hal_poll_loops_from_timeout_us(u32 timeout_us)
{
	u32 loops = DIV_ROUND_UP(timeout_us, 10);

	return loops ? loops : 1;
}

/**
 * hal_wait_for_reg() - Poll a register until a masked field equals an expected
 *                      value, with a microsecond-granularity timeout.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @mask:       Bitmask applied to the register value before comparison.
 * @expected:   Required value of (reg & mask) for success.
 * @timeout_us: Maximum poll time in microseconds; checked in 10 us steps.
 *
 * This is the core poll primitive.  Prefer this for new call sites.
 * The convenience wrappers hal_wait_for_set_reg() and hal_wait_for_clear_reg()
 * cover the two most common cases:
 *   hal_wait_for_set_reg(off, mask, us)   == hal_wait_for_reg(off, mask, mask, us)
 *   hal_wait_for_clear_reg(off, mask, us) == hal_wait_for_reg(off, mask, 0,    us)
 *
 * Returns 0 on success, -ETIMEDOUT if the condition was not met within
 * @timeout_us.
 */
int hal_wait_for_reg(u32 offset, u32 mask, u32 expected, u32 timeout_us)
{
	u32 val = 0;
	u32 timeout = hal_poll_loops_from_timeout_us(timeout_us);

	while (timeout--) {
		hal_read_reg(offset, &val);
		if ((val & mask) == expected) {
			return 0;
		}
		oal_udelay(10);
	}

	return -ETIMEDOUT;
}

/**
 * hal_wait_for_set_reg() - Poll until all bits in @mask are set in a register.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @mask:       Bitmask; success when (reg & mask) == mask.
 * @timeout_us: Maximum poll time in microseconds; checked in 10 us steps.
 *
 * Wrapper around hal_wait_for_reg() with expected = @mask.
 *
 * Returns 0 on success, -ETIMEDOUT if the bits did not set within @timeout_us.
 */
int hal_wait_for_set_reg(u32 offset, u32 mask, u32 timeout_us)
{
	return hal_wait_for_reg(offset, mask, mask, timeout_us);
}

/**
 * hal_wait_for_clear_reg() - Poll until all bits in @mask are clear in a register.
 * @offset:     Register byte offset relative to the display MMIO base.
 * @mask:       Bitmask; success when (reg & mask) == 0.
 * @timeout_us: Maximum poll time in microseconds; checked in 10 us steps.
 *
 * Wrapper around hal_wait_for_reg() with expected = 0.
 *
 * Returns 0 on success, -ETIMEDOUT if the bits did not clear within @timeout_us.
 */
int hal_wait_for_clear_reg(u32 offset, u32 mask, u32 timeout_us)
{
	return hal_wait_for_reg(offset, mask, 0, timeout_us);
}

/**
 * registers_init() - Initialize the HAL register management subsystem.
 *
 * Called once during module init.  Currently a no-op beyond a debug log;
 * the MMIO base is set separately via hal_set_mmio_base() at probe time.
 */
void registers_init(void) { DBG("HAL: Register management initialized\n"); }
