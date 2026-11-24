/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file ggtt_format.c
 * @brief Userspace reference checks for TGL GGTT PTE encoding.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_tgl_address_and_present                           | TGL GGTT address and present bits      |
 * | 02 | P2  | subtest_02_tgl_attributes_do_not_change_pte                  | cache/compression attrs ignored in PTE |
 */

#include "ggtt_tgl_pte.h"
#include "iegd_igt_core.h"

/**
 * subtest_01_tgl_address_and_present - Check Gen12 address alignment and validity
 *
 * Return: IEGD_IGT_RESULT_SUCCESS on success, failure result on assertion failure.
 */
static int subtest_01_tgl_address_and_present(void)
{
	uint64_t entry = iegd_igt_encode_tgl_pte(0x12345abcULL, false, false);

	IEGD_IGT_ASSERT_EQ(entry, 0x12345001ULL, "TGL PTE expected 0x%llx, got 0x%llx", 0x12345001ULL,
					   (unsigned long long)entry);
	IEGD_IGT_ASSERT((entry & 0xffeULL) == 0, "TGL PTE set unsupported low bits: 0x%llx",
					(unsigned long long)(entry & 0xffeULL));

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * subtest_02_tgl_attributes_do_not_change_pte - Check ignored Gen12 PTE attributes
 *
 * Return: IEGD_IGT_RESULT_SUCCESS on success, failure result on assertion failure.
 */
static int subtest_02_tgl_attributes_do_not_change_pte(void)
{
	const uint64_t expected = 0x2000a001ULL;
	const bool values[] = {false, true};
	unsigned int wc_index = 0;
	unsigned int compression_index = 0;

	for (wc_index = 0; wc_index < sizeof(values) / sizeof(values[0]); wc_index++) {
		for (compression_index = 0; compression_index < sizeof(values) / sizeof(values[0]); compression_index++) {
			uint64_t entry = iegd_igt_encode_tgl_pte(0x2000a000ULL, values[wc_index], values[compression_index]);

			IEGD_IGT_ASSERT_EQ(entry, expected, "TGL PTE changed for wc=%u compressed=%u: 0x%llx", wc_index,
							   compression_index, (unsigned long long)entry);
		}
	}

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * main - Run the userspace TGL GGTT format reference checks
 * @argc: Number of command-line arguments
 * @argv: Command-line arguments passed to the IGT runner
 *
 * Return: Exit status from the IGT runner.
 */
int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{.name = "subtest_01_tgl_address_and_present",
		 .description = "TGL GGTT address and present bits",
		 .run = subtest_01_tgl_address_and_present},
		{.name = "subtest_02_tgl_attributes_do_not_change_pte",
		 .description = "TGL GGTT ignores cache and compression attributes",
		 .run = subtest_02_tgl_attributes_do_not_change_pte},
	};

	return iegd_igt_main("ggtt_format", "Userspace reference checks for TGL GGTT PTE format", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv);
}