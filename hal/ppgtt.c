/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "oal.h"
#include "oal_rbtree.h"
#include "iegd.h"
#include "idr.h"
#include "vam.h"
#include "ppgtt.h"
#include "ggtt.h"
#include "file_priv.h"
#include "buffer.h"

#define IEGD_PPGTT_PTE_PRESENT 1ULL
#define IEGD_PPGTT_PTE_RW 2ULL
#define IEGD_PPGTT_PTE_PAT0 (1ULL << 3)
#define IEGD_PPGTT_PTE_PAT1 (1ULL << 4)
#define IEGD_PPGTT_PTE_PAT2 (1ULL << 7)
#define IEGD_PPGTT_PTE_PAT3 (1ULL << 62)
#define IEGD_PPGTT_PTE_PAT4 (1ULL << 61)

static void unbind_in_range(struct iegd_ppgtt *ppgtt, u64 address, u64 size);

#define BYTE_PER_ENTRY 8ULL
#define ENTRIES_PER_PDE (PAGE_SIZE / BYTE_PER_ENTRY)
#define LAYER_SHIFT(layer) (12 + (layer) * 9)
#define SCRATCH_PDE(ppgtt, layer) ((ppgtt)->pt_root.scratch_pde[layer])

#define IEGD_PD_COMMON_FIELDS                                                                                          \
	u32 ref_count;                                                                                                     \
	oal_page_t *pde_page;                                                                                              \
	oal_dma_addr_t dma_addr;                                                                                           \
	u64 *pde_base;

/**
 * struct iegd_pd_node - Internal PPGTT directory node
 * @ref_count: Number of valid child entries
 * @pde_page: Backing page for the directory
 * @dma_addr: DMA address of the directory page
 * @pde_base: CPU mapping of the directory page
 * @pd_node: Child directory/page-table pointers
 */
struct iegd_pd_node
{
	IEGD_PD_COMMON_FIELDS
	struct iegd_pd_node *pd_node[ENTRIES_PER_PDE];
};

/**
 * struct iegd_pt_node - Leaf PPGTT page-table node
 * @ref_count: Number of valid child entries
 * @pde_page: Backing page for the table
 * @dma_addr: DMA address of the table page
 * @pde_base: CPU mapping of the table page
 */
struct iegd_pt_node
{
	IEGD_PD_COMMON_FIELDS
};
/**
 * @brief Allocate a page directory node for PPGTT page tables
 * @param ppgtt Pointer to the PPGTT structure
 * @param layer Page table layer (LAYER_PT for page table, others for directories)
 * @return Pointer to allocated node on success, NULL on failure
 *
 * Allocates either a leaf page table node (iegd_pt_node) or an internal
 * directory node (iegd_pd_node) based on the layer. Each node contains:
 * - A reference count tracking number of valid entries
 * - A physical page for storing PTEs/PDEs
 * - A kernel virtual mapping (pde_base) to that page
 * - A DMA address (dma_addr) used when encoding page table entries
 */
static void *alloc_pd_node(struct iegd_ppgtt *ppgtt, enum pd_layer layer)
{
	u32 size = (layer == LAYER_PT) ? sizeof(struct iegd_pt_node) : sizeof(struct iegd_pd_node);

	struct iegd_pd_node *pd = oal_zalloc(size);
	if (!pd) {
		DBG("iegd ppgtt: Failed to allocate page directory\n");
		return NULL;
	}

	pd->pde_page = oal_alloc_page(GFP_KERNEL);
	if (!pd->pde_page) {
		DBG("iegd ppgtt: Failed to allocate page directory page\n");
		goto err_free_pd;
	}

	if (oal_set_pages_array_wc(&pd->pde_page, 1)) {
		DBG("iegd ppgtt: Failed to set page directory page cache attribute to WC\n");
		goto err_free_page;
	}

	pd->pde_base = oal_vmap(&pd->pde_page, 1, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	if (!pd->pde_base) {
		DBG("iegd ppgtt: Failed to WC-map page directory page\n");
		goto err_set_wb;
	}
	memset(pd->pde_base, 0, PAGE_SIZE);

	pd->dma_addr = oal_dma_map_page(PPGTT_TO_DEV(ppgtt), pd->pde_page, 0, PAGE_SIZE, DMA_TO_DEVICE);
	if (oal_dma_mapping_error(PPGTT_TO_DEV(ppgtt), pd->dma_addr)) {
		DBG("iegd ppgtt: Failed to map page directory page for DMA\n");
		goto err_unmap_page;
	}
	return pd;

err_unmap_page:
	oal_vunmap(pd->pde_base);
err_set_wb:
	oal_set_pages_array_wb(&pd->pde_page, 1);
err_free_page:
	oal___free_page(pd->pde_page);
err_free_pd:
	oal_free(pd);
	return NULL;
}

/**
 * @brief Free a page directory node
 * @param ppgtt Pointer to the PPGTT structure
 * @param pd Pointer to the node to free (iegd_pd_node or iegd_pt_node)
 *
 * Unmaps the DMA mapping and kernel virtual mapping, frees the physical page,
 * and frees the node structure itself. Safe to call on any node type (PT or PD).
 */
static void free_pd_node(struct iegd_ppgtt *ppgtt, void *pd)
{
	struct iegd_pt_node *pt_common = (struct iegd_pt_node *)pd;
	oal_vunmap(pt_common->pde_base);
	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), (oal_dma_addr_t)pt_common->dma_addr, PAGE_SIZE, DMA_TO_DEVICE);
	oal_set_pages_array_wb(&pt_common->pde_page, 1);
	oal___free_page(pt_common->pde_page);
	oal_free(pt_common);
}

/**
 * @brief Map a PAT index (0..31) into the scattered PPGTT PTE PAT bits.
 *
 * The 5-bit PAT index is spread across five non-contiguous bits in the PTE:
 *   idx bit 0 -> PTE bit 3  (PAT0)
 *   idx bit 1 -> PTE bit 4  (PAT1)
 *   idx bit 2 -> PTE bit 7  (PAT2)
 *   idx bit 3 -> PTE bit 62 (PAT3)
 *   idx bit 4 -> PTE bit 61 (PAT4)
 */
static inline u64 pat_index_to_pte_bits(u32 idx)
{
	u64 bits = 0;
	if (idx & (1U << 0)) {
		bits |= IEGD_PPGTT_PTE_PAT0;
	}
	if (idx & (1U << 1)) {
		bits |= IEGD_PPGTT_PTE_PAT1;
	}
	if (idx & (1U << 2)) {
		bits |= IEGD_PPGTT_PTE_PAT2;
	}
	if (idx & (1U << 3)) {
		bits |= IEGD_PPGTT_PTE_PAT3;
	}
	if (idx & (1U << 4)) {
		bits |= IEGD_PPGTT_PTE_PAT4;
	}
	return bits;
}

/**
 * @brief Encode a PPGTT entry with a caller-selected PAT index.
 *
 * Used for leaf PTEs when the caller needs a specific PAT entry — e.g.
 * a COMP_EN entry for Xe2 flat-CCS render compression.  See xe2_pat_table[]
 * in hal/device.c for the PAT layout.
 */
static inline u64 encode_leaf_pte(u64 addr, u32 pat_index)
{
	return (addr & PAGE_MASK) | IEGD_PPGTT_PTE_PRESENT | IEGD_PPGTT_PTE_RW | pat_index_to_pte_bits(pat_index);
}

/**
 * @brief Encode a DMA address into a PPGTT page table entry
 * @param addr DMA address to encode
 * @param is_wc true for write-combined, false for write-back
 * @param platform Owning device's platform; selects the PAT index table
 * @return Encoded entry value with PAT bits, present, and read/write flags
 *
 * Used for entries at all levels of the 4-level page table hierarchy:
 * leaf PTEs (page table → 4K pages), PDEs (page directory → page tables),
 * PDPEs (PDP → page directories), and PML4Es (PML4 → PDPs).
 *
 * The PTE format (present, R/W, and PAT-index bit positions) is shared
 * across all levels and platforms, but the PAT index numbers are not:
 * Xe2 (see xe2_pat_table[] in hal/device_xe2.c) orders WB at index 2 and
 * UC at index 3, while TGL (see gen12_pat_table[] in hal/device_tgl.c)
 * orders WB at index 0 and WC at index 1. Selecting the Xe2 indices on
 * TGL would silently swap in UC/WT entries for WC/WB allocations.
 *
 * For directory entries (PDE/PDPE/PML4E) that point to page table
 * structures, callers pass is_wc=true since page tables are WC-mapped.
 * For leaf PTEs that map buffer pages, callers pass the buffer's is_wc flag.
 */
static inline u64 encode_pte(u64 addr, bool is_wc, enum iegd_platform platform)
{
	u32 pat_index = is_wc ? 3 : 2;

	if (platform == IEGD_PLATFORM_TGL) {
		pat_index = is_wc ? 1 : 0;
	}

	return encode_leaf_pte(addr, pat_index);
}

typedef struct iegd_pd_node *(pt_node_func)(struct page_table_root *, u64 *);

/**
 * union pt_offsets - Bitfield view of a 48-bit GPU virtual address
 */
union pt_offsets
{
	struct
	{
		u64 reserved0 : 12;
		u64 page : 9;
		u64 pt : 9;
		u64 pd : 9;
		u64 pdp : 9;
		u64 reserved1 : 16;
	};
	u64 addr;
};
static inline u64 get_pd_offset(int layer, u64 address)
{
	return (address & GENMASK_ULL(LAYER_SHIFT(layer) + 8, LAYER_SHIFT(layer))) >> LAYER_SHIFT(layer);
}

/**
 * @brief Get the PML4 (top-level) page directory node
 * @param root Pointer to the page table root
 * @param addr Address (unused, required for function signature uniformity)
 * @return Pointer to the PML4 node
 */
static inline struct iegd_pd_node *pml4_node(struct page_table_root *root) { return root->pd; }
/**
 * @brief Get the PDP (Page Directory Pointer) node for an address
 * @param root Pointer to the page table root
 * @param addr Pointer to the GPU virtual address
 * @return Pointer to the PDP node
 */
static inline struct iegd_pd_node *pdp_node(struct page_table_root *root, const u64 *addr)
{
	const union pt_offsets *offsets = (const union pt_offsets *)addr;
	return root->pd->pd_node[offsets->pdp];
}
/**
 * @brief Get the PD (Page Directory) node for an address
 * @param root Pointer to the page table root
 * @param addr Pointer to the GPU virtual address
 * @return Pointer to the PD node
 */
static inline struct iegd_pd_node *pd_node(struct page_table_root *root, const u64 *addr)
{
	const union pt_offsets *offsets = (const union pt_offsets *)addr;
	struct iegd_pd_node *pdp = root->pd->pd_node[offsets->pdp];
	return pdp ? pdp->pd_node[offsets->pd] : NULL;
}
/**
 * @brief Get the PT (Page Table) node for an address
 * @param root Pointer to the page table root
 * @param addr Pointer to the GPU virtual address
 * @return Pointer to the PT node
 */
static inline struct iegd_pd_node *pt_node(struct page_table_root *root, const u64 *addr)
{
	const union pt_offsets *offsets = (const union pt_offsets *)addr;
	struct iegd_pd_node *pdp = root->pd->pd_node[offsets->pdp];
	struct iegd_pd_node *pd = pdp ? pdp->pd_node[offsets->pd] : NULL;
	return pd ? pd->pd_node[offsets->pt] : NULL;
}

/**
 * @brief Get page directory node for a given layer
 * @param root Pointer to the page table root
 * @param addr Pointer to the GPU virtual address
 * @param layer Page table layer to retrieve
 * @return Pointer to the requested PD node
 */
static inline struct iegd_pd_node *get_pd_node(struct page_table_root *root, u64 *addr, int layer)
{
	switch (layer) {
	case LAYER_PT:
		return pt_node(root, addr);
	case LAYER_PD:
		return pd_node(root, addr);
	case LAYER_PDP:
		return pdp_node(root, addr);
	case LAYER_PGD:
		return pml4_node(root);
	default:
		break;
	}
	return NULL;
}

/**
 * @brief Calculate the next aligned address for a page table layer
 * @param layer Page table layer (LAYER_PT, LAYER_PD, etc.)
 * @param address Current address
 * @return Next address aligned to the layer's granularity
 */
static inline u64 next_address(int layer, u64 address) { return address + (1ULL << LAYER_SHIFT(layer)); }

/**
 * @brief Initialize scratch page structures for PPGTT
 * @param ppgtt Pointer to the PPGTT structure
 * @return true on success, false on failure
 *
 * Creates a scratch page and corresponding page table hierarchy that maps
 * to it. This provides safe fallback mappings for unallocated regions,
 * preventing GPU faults when accessing unmapped addresses. The scratch
 * page is allocated from the PPGTT's VAM space and referenced by all
 * initially empty page table entries.
 *
 * Page-table nodes and the scratch page are programmed via DMA-mapped
 * addresses rather than CPU physical addresses.
 */
static bool scratch_page_init(struct iegd_ppgtt *ppgtt)
{
	int i = 0;
	struct iegd_pd_node *pd_nodes[LAYER_MAX] = {0};
	struct page_table_root *root = &ppgtt->pt_root;

	root->scratch_vam = vam_alloc(&ppgtt->vam, PAGE_SIZE, 1);
	if (!root->scratch_vam) {
		DBG("iegd ppgtt: Failed to allocate scratch VAM node\n");
		return false;
	}

	for (i = LAYER_PDP; i >= LAYER_PT; i--) {
		pd_nodes[i] = alloc_pd_node(ppgtt, i);
		if (!pd_nodes[i]) {
			DBG("iegd ppgtt: Failed to allocate scratch pd node\n");
			goto err_free_pd_nodes;
		}
		/* Scratch nodes must have ref_count=1 so unbind_in_range()
		 * can never drive their count to zero and free them. */
		pd_nodes[i]->ref_count = 1;
		u64 scratch_addr = (u64)root->scratch_vam->addr;
		struct iegd_pd_node *parent = get_pd_node(root, &scratch_addr, i + 1);
		u32 parent_offset = get_pd_offset(i + 1, root->scratch_vam->addr);
		if (!parent) {
			DBG("iegd ppgtt: Invalid parent pd node\n");
			goto err_free_pd_nodes;
		}
		parent->ref_count = 1;
		parent->pd_node[parent_offset] = pd_nodes[i];

		root->scratch_pde[i + 1] = encode_pte((u64)pd_nodes[i]->dma_addr, true, ppgtt->dev->platform);
		for (int j = 0; j < ENTRIES_PER_PDE; j++) {
			parent->pde_base[j] = root->scratch_pde[i + 1];
		}
	}

	root->scratch_page = oal_alloc_page(GFP_KERNEL);
	if (!root->scratch_page) {
		DBG("iegd ppgtt: Failed to allocate scratch page\n");
		goto err_free_vam;
	}

	u64 *scratch = oal_kmap(root->scratch_page);
	if (!scratch) {
		DBG("iegd ppgtt: Failed to map scratch page\n");
		goto err_free_page;
	}
	memset(scratch, 0, PAGE_SIZE);
	oal_kunmap(root->scratch_page);

	root->scratch_dma_addr = oal_dma_map_page(PPGTT_TO_DEV(ppgtt), root->scratch_page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);

	if (oal_dma_mapping_error(PPGTT_TO_DEV(ppgtt), root->scratch_dma_addr)) {
		DBG("iegd ppgtt: Failed to map scratch page for DMA\n");
		goto err_free_page;
	}

	root->scratch_pde[LAYER_PT] = encode_pte((u64)root->scratch_dma_addr, false, ppgtt->dev->platform);
	for (i = 0; i < ENTRIES_PER_PDE; i++) {
		pd_nodes[LAYER_PT]->pde_base[i] = root->scratch_pde[LAYER_PT];
	}

	oal_wmb();

	return true;

err_free_page:
	oal___free_page(root->scratch_page);
err_free_vam:
	vam_free(&ppgtt->vam, root->scratch_vam);
err_free_pd_nodes:
	for (i = LAYER_PDP; i >= LAYER_PT; i--) {
		if (pd_nodes[i]) {
			free_pd_node(ppgtt, pd_nodes[i]);
		}
	}
	return false;
}

/**
 * @brief Clean up scratch page structures
 * @param ppgtt Pointer to the PPGTT structure
 *
 * Directly frees the scratch page hierarchy without going through unbind_in_range.
 * Since we created this specific structure, we can tear it down directly.
 * Must be called before pt_root_fini. This also unmaps the scratch page DMA
 * mapping tracked in the page table root.
 */
static void scratch_page_fini(struct iegd_ppgtt *ppgtt)
{
	struct page_table_root *root = &ppgtt->pt_root;
	u64 scratch_addr = (u64)root->scratch_vam->addr;

	/* Free scratch page table hierarchy in reverse order */
	for (int i = LAYER_PT; i <= LAYER_PDP; i++) {
		struct iegd_pd_node *parent = get_pd_node(root, &scratch_addr, i + 1);
		u32 parent_offset = get_pd_offset(i + 1, root->scratch_vam->addr);
		struct iegd_pd_node *child = parent->pd_node[parent_offset];

		if (child) {
			free_pd_node(ppgtt, child);
			parent->pd_node[parent_offset] = NULL;
		}
	}

	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), root->scratch_dma_addr, PAGE_SIZE, DMA_BIDIRECTIONAL);

	oal___free_page(root->scratch_page);
	vam_free(&ppgtt->vam, root->scratch_vam);
	oal_wmb();
}

/**
 * @brief Allocate and initialize the PPGTT root page
 * @param ppgtt Pointer to the PPGTT structure (pt_root.pd must already be set)
 * @return true on success, false on failure
 *
 * Allocates a single page for the PPGTT root pointer table, marks it
 * write-combining (WC), DMA-maps it, and vmaps it with WC semantics.
 * The first entry (root[0]) is programmed with the PML4 DMA address
 * encoded via encode_pte(). The resulting root_dma_addr is what gets
 * written into the context image PTBP registers.
 */
static bool root_page_init(struct iegd_ppgtt *ppgtt)
{
	u64 *root = NULL;
	struct page_table_root *pt_root = &ppgtt->pt_root;

	pt_root->root_page = oal_alloc_page(GFP_KERNEL);
	if (!pt_root->root_page) {
		ERR("iegd ppgtt: Failed to allocate page for PPGTT root\n");
		return false;
	}

	if (oal_set_pages_array_wc(&pt_root->root_page, 1)) {
		ERR("iegd ppgtt: Failed to set PPGTT root page cache attribute to WC\n");
		goto err_set_wc;
	}

	pt_root->root_dma_addr = oal_dma_map_page(PPGTT_TO_DEV(ppgtt), pt_root->root_page, 0, PAGE_SIZE, DMA_TO_DEVICE);
	if (oal_dma_mapping_error(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr)) {
		ERR("iegd ppgtt: Failed to map PPGTT root page for DMA\n");
		goto err_dma_map;
	}

	root = oal_vmap(&pt_root->root_page, 1, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	if (!root) {
		ERR("iegd ppgtt: Failed to vmap PPGTT root page\n");
		goto err_vmap;
	}
	memset(root, 0, PAGE_SIZE);
	root[0] = encode_pte(pt_root->pd->dma_addr, true, ppgtt->dev->platform);
	oal_vunmap(root);

	oal_wmb();

	return true;
err_vmap:
	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr, PAGE_SIZE, DMA_TO_DEVICE);
err_dma_map:
	oal_set_pages_array_wb(&pt_root->root_page, 1);
err_set_wc:
	oal___free_page(pt_root->root_page);
	return false;
}

/**
 * @brief Tear down the PPGTT root page
 * @param ppgtt Pointer to the PPGTT structure
 *
 * Unmaps the root page DMA mapping, restores the page cache attributes
 * from WC back to WB via set_pages_array_wb(), and frees the page.
 * Must be called before the PML4 page directory is freed.
 */
static void root_page_fini(struct iegd_ppgtt *ppgtt)
{
	struct page_table_root *pt_root = &ppgtt->pt_root;

	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr, PAGE_SIZE, DMA_TO_DEVICE);
	oal_set_pages_array_wb(&pt_root->root_page, 1);
	oal___free_page(pt_root->root_page);
	oal_wmb();
}

/**
 * @brief Initialize the PPGTT page table root structure
 * @param ppgtt Pointer to the PPGTT structure
 * @return true on success, false on failure
 *
 * Allocates the top-level PML4 page directory and initializes the
 * scratch page hierarchy. The PML4 serves as the root of the 4-level
 * page table structure for 48-bit virtual addressing.
 */
static bool pt_root_init(struct iegd_ppgtt *ppgtt)
{
	struct page_table_root *pt_root = &ppgtt->pt_root;

	pt_root->pd = alloc_pd_node(ppgtt, LAYER_PGD);
	if (!pt_root->pd) {
		return false;
	}
	pt_root->pd->ref_count = 1;

	if (!scratch_page_init(ppgtt)) {
		ERR("iegd ppgtt: Failed to initialize scratch page\n");
		goto err_scratch_init;
	}

	if (!root_page_init(ppgtt)) {
		ERR("iegd ppgtt: Failed to initialize page table root\n");
		goto err_root_page_init;
	}
	return true;

err_root_page_init:
	scratch_page_fini(ppgtt);
err_scratch_init:
	free_pd_node(ppgtt, pt_root->pd);
	return false;
}

/**
 * @brief Clean up the PPGTT page table root structure
 * @param ppgtt Pointer to the PPGTT structure
 * @return true (always succeeds)
 *
 * Tears down the scratch page hierarchy and frees the PML4 page directory.
 * After this call, the page table root is invalid and the PPGTT cannot
 * be used for address translations.
 */
static bool pt_root_fini(struct iegd_ppgtt *ppgtt)
{
	struct page_table_root *pt_root = &ppgtt->pt_root;

	root_page_fini(ppgtt);
	scratch_page_fini(ppgtt);
	free_pd_node(ppgtt, pt_root->pd);
	pt_root->pd = NULL;
	return true;
}

/**
 * @brief Allocate page table structures for PPGTT binding
 * @param ppgtt Pointer to the PPGTT structure
 * @param address GPU virtual address to prepare page tables for
 * @param size Size of the address range in bytes
 * @return true on success, false if allocation fails
 *
 * This function allocates the hierarchical page table structures needed to
 * map a range of GPU virtual addresses. It traverses from PML4 layer down
 * through the PT layer, allocating page directory and page table nodes as
 * needed at each level. Existing nodes are reused if already present.
 *
 * Parent directory entries (PML4E/PDPE/PDE) are programmed via encode_pte()
 * with child page-table DMA addresses.
 *
 * The function operates in a preparation phase, allocating page tables and
 * programming directory entries but not filling leaf PTEs with actual buffer
 * mappings. Page tables are allocated on-demand only for the specific address
 * range being bound.
 */
static bool bind_alloc(struct iegd_ppgtt *ppgtt, u64 address, u64 size)
{
	struct page_table_root *root = &ppgtt->pt_root;
	u32 offset = 0;
	for (int layer = LAYER_PGD; layer > LAYER_PT; layer--) {
		u64 aligned_addr = ALIGN_DOWN(address, 1ULL << LAYER_SHIFT(layer));
		u64 aligned_size = ALIGN(size + address - aligned_addr, 1ULL << LAYER_SHIFT(layer));
		for (u32 pd_pages = aligned_size >> LAYER_SHIFT(layer); pd_pages; pd_pages--) {
			struct iegd_pd_node *pd = get_pd_node(root, &aligned_addr, layer);
			offset = get_pd_offset(layer, aligned_addr);
			if (pd->pd_node[offset] == NULL) {
				struct iegd_pd_node *child = (struct iegd_pd_node *)alloc_pd_node(ppgtt, layer - 1);
				if (!child) {
					return false;
				}
				for (int i = 0; i < ENTRIES_PER_PDE; i++) {
					child->pde_base[i] = SCRATCH_PDE(ppgtt, layer - 1);
				}

				pd->pd_node[offset] = child;
				pd->pde_base[offset] = encode_pte((u64)child->dma_addr, true, ppgtt->dev->platform);
				pd->ref_count++;
			}
			aligned_addr = next_address(layer, aligned_addr);
		}
	}
	return true;
}

struct ppgtt_bind_segment_context
{
	struct page_table_root *root;
	u64 address;
	u32 total_pages;
	u32 page_idx;
	u32 pat_index;
	bool is_compressed;
	oal_dma_addr_t dbg_dma_min;
	oal_dma_addr_t dbg_dma_max;
};

static int ppgtt_bind_segment(oal_dma_addr_t dma_addr, size_t len, void *data)
{
	struct ppgtt_bind_segment_context *context = data;
	unsigned int page_count = len / PAGE_SIZE;
	unsigned int j = 0;

	if (context->page_idx > context->total_pages || page_count > context->total_pages - context->page_idx) {
		return -E2BIG;
	}

	for (j = 0; j < page_count && context->page_idx < context->total_pages; j++) {
		struct iegd_pt_node *pt = (struct iegd_pt_node *)pt_node(context->root, &context->address);
		u32 offset = get_pd_offset(LAYER_PT, context->address);

		pt->pde_base[offset] = encode_leaf_pte((u64)dma_addr, context->pat_index);
		pt->ref_count++;
		context->address = next_address(LAYER_PT, context->address);
		if (context->is_compressed) {
			if (dma_addr < context->dbg_dma_min) {
				context->dbg_dma_min = dma_addr;
			}
			if (dma_addr > context->dbg_dma_max) {
				context->dbg_dma_max = dma_addr;
			}
		}
		dma_addr += PAGE_SIZE;
		context->page_idx++;
	}

	return 0;
}

/**
 * @brief Commit buffer page mappings to PPGTT page tables
 * @param root Pointer to the page table root
 * @param bo Pointer to the buffer containing DMA-mapped segments
 * @param address Starting GPU virtual address
 * @param size Size of the mapping in bytes
 * @param pat_index_override PAT index to use for every leaf PTE, or a negative
 *        value to derive it from the platform and bo->is_wc/is_compressed
 * @param platform Owning device's platform; selects the PAT index table
 * @return true if every page of the range was mapped, false if the buffer's
 *         DMA segments did not exactly cover the range
 *
 * Fills in the lowest-level page table entries (PTEs) with DMA
 * addresses from the buffer's DMA-mapped segments, encoded via encode_leaf_pte()
 * using the PAT index selected for the platform and buffer cache mode. Must be
 * called after bind_alloc has allocated the page table hierarchy. Updates
 * reference counts as PTEs are filled.
 */
static bool bind_commit(struct page_table_root *root, struct iegd_buffer_object *bo, u64 address, u64 size,
						int pat_index_override, enum iegd_platform platform)
{
	/*
	 * Select the PAT index for this buffer's leaf PTEs.  Compressed
	 * GPUVMs use a PAT entry with COMP_EN=1 so Xe2 flat-CCS routes writes
	 * through the metadata region; non-compressed GPUVMs get the
	 * historical WB/WC entries.  See xe2_pat_table[] in hal/device.c.
	 * TGL has no COMP_EN encoding and orders WB/WC at indices 0/1 (see
	 * gen12_pat_table[] in hal/device_tgl.c); TGL never sets is_compressed
	 * since flat-CCS is unconditionally unsupported there.
	 */
	u32 pat_index = 0;

	if (pat_index_override >= 0) {
		pat_index = (u32)pat_index_override;
	} else if (platform == IEGD_PLATFORM_TGL) {
		pat_index = bo->is_wc ? 1 : 0;
	} else if (bo->is_compressed) {
		pat_index = bo->is_wc ? 12 : 9; /* comp_en variants */
	} else {
		pat_index = bo->is_wc ? 3 : 2;
	}

	if (bo->is_compressed) {
		DBG("iegd: ppgtt bind compressed GPUVM: va=0x%llx size=%llu is_wc=%d pat_index=%u\n",
			(unsigned long long)address, (unsigned long long)size, (int)bo->is_wc, pat_index);
	}

	/* Track DMA address range across all pages of the GPUVM. For a compressed
	 * GPUVM on flat-CCS-enabled platforms, HW writes CCS metadata at
	 * (base + DPA/512); any
	 * page whose DPA falls outside the BIOS-provisioned CCS coverage region
	 * silently bypasses compression. Log min/max so we can correlate a
	 * missing-compression symptom with pages above 4 GB. */
	struct ppgtt_bind_segment_context context = {
		.root = root,
		.address = address,
		.total_pages = ALIGN(size, PAGE_SIZE) / PAGE_SIZE,
		.pat_index = pat_index,
		.is_compressed = bo->is_compressed,
		.dbg_dma_min = (oal_dma_addr_t)~0ULL,
	};
	int ret = 0;

	ret = oal_sg_table_for_each_dma_segment(bo->sg_table, ppgtt_bind_segment, &context);
	if (ret) {
		return false;
	}
	if (context.page_idx != context.total_pages) {
		return false;
	}

	if (bo->is_compressed) {
		DBG("iegd: compressed GPUVM DPA range: min=0x%llx max=0x%llx (max %s 4GB)\n",
			(unsigned long long)context.dbg_dma_min, (unsigned long long)context.dbg_dma_max,
			(context.dbg_dma_max >= 0x100000000ULL) ? ">=" : "<");
	}

	return true;
}

/**
 * @brief Unbind a GPU virtual address range from PPGTT
 * @param ppgtt Pointer to the PPGTT structure
 * @param address Starting GPU virtual address to unbind
 * @param size Size of the range in bytes
 *
 * Clears page table entries for the specified address range and replaces
 * them with scratch page references.  Operates bottom-up from LAYER_PT
 * through LAYER_PDP: the PT pass clears individual PTEs (4KB step) and
 * frees empty PT nodes (decrementing parent PD ref_count); higher-layer
 * passes check whether nodes were fully emptied by the layer below and
 * garbage-collect them.
 *
 * Iteration step sizes avoid revisiting the same node: the PT pass
 * steps per PTE (4KB), while PD and PDP passes step at their parent's
 * entry granularity (1GB and 512GB respectively) so each node is visited
 * exactly once.
 *
 * A NULL check on get_pd_node() handles the bind_alloc partial-failure
 * cleanup path.  bind_alloc allocates top-down (PML4 -> PDP -> PD -> PT)
 * across the full range at each layer before descending, so a failure at
 * any layer leaves lower-level nodes unallocated.  The walk helpers
 * pt_node()/pd_node() are NULL-safe — they return NULL when an
 * intermediate node is missing — so get_pd_node() safely returns NULL
 * for any address whose page table hierarchy was never fully built.
 */
static void unbind_in_range(struct iegd_ppgtt *ppgtt, u64 address, u64 size)
{
	struct page_table_root *root = &ppgtt->pt_root;

	for (int layer = LAYER_PT; layer < LAYER_PGD; layer++) {
		/*
		 * Step at the node's address coverage so each node is visited
		 * once: PT=4KB (per PTE), PD=1GB, PDP=512GB.
		 */
		u32 shift = (layer == LAYER_PT) ? LAYER_SHIFT(layer) : LAYER_SHIFT(layer + 1);
		u64 aligned_addr = ALIGN_DOWN(address, 1ULL << shift);
		u64 aligned_size = ALIGN(size + address - aligned_addr, 1ULL << shift);
		for (u32 pd_pages = aligned_size >> shift; pd_pages; pd_pages--) {
			struct iegd_pd_node *pd = get_pd_node(root, &aligned_addr, layer);
			u32 offset = 0;

			if (!pd) {
				aligned_addr += 1ULL << shift;
				continue;
			}
			offset = get_pd_offset(layer, aligned_addr);
			if (layer == LAYER_PT) {
				struct iegd_pt_node *pt = (struct iegd_pt_node *)pd;
				if (SCRATCH_PDE(ppgtt, layer) != pt->pde_base[offset]) {
					pt->pde_base[offset] = SCRATCH_PDE(ppgtt, layer);
					pt->ref_count--;
				}
			}

			if (pd->ref_count == 0) {
				struct iegd_pd_node *parent_pd = get_pd_node(root, &aligned_addr, layer + 1);
				u32 parent_offset = get_pd_offset(layer + 1, aligned_addr);
				parent_pd->pde_base[parent_offset] = SCRATCH_PDE(ppgtt, layer + 1);
				parent_pd->pd_node[parent_offset] = NULL;
				parent_pd->ref_count--;
				free_pd_node(ppgtt, pd);
			}
			aligned_addr += 1ULL << shift;
		}
	}
}

/**
 * @brief Bind a buffer to the PPGTT
 * @param ppgtt Pointer to the PPGTT structure
 * @param bo Pointer to the buffer to bind
 * @param ppgtt_vam_node VAM node containing the allocated GPU virtual address range
 * @param pat_index_override Per-binding PPGTT leaf-PTE PAT index, or -1 to
 *                            derive from bo->is_wc + bo->is_compressed
 *
 * Binds a buffer to the PPGTT by mapping its DMA addresses to GPU virtual
 * addresses. Allocates any needed page table structures via bind_alloc(),
 * then programs leaf PTEs with buffer DMA addresses via bind_commit().
 * On allocation failure the partially-built tables are cleaned up.
 *
 * Caller must ensure the buffer has a valid DMA-mapped SG table.
 */
bool ppgtt_bind(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node,
				int pat_index_override)
{
	u64 addr = ppgtt_vam_node->addr;
	oal_mutex_lock(&ppgtt->lock);
	if (!bind_alloc(ppgtt, addr, bo->size)) {
		unbind_in_range(ppgtt, addr, bo->size);
		goto error_unlock;
	}
	if (!bind_commit(&ppgtt->pt_root, bo, addr, bo->size, pat_index_override, ppgtt->dev->platform)) {
		unbind_in_range(ppgtt, addr, bo->size);
		goto error_unlock;
	}
	oal_atomic_set(&ppgtt->tlb_invalidation, 1);
	oal_mutex_unlock(&ppgtt->lock);
	return true;
error_unlock:
	oal_mutex_unlock(&ppgtt->lock);
	return false;
}

/**
 * @brief Unbind a buffer from the PPGTT
 * @param ppgtt Pointer to the PPGTT structure
 * @param bo Pointer to the buffer to unbind
 * @param ppgtt_vam_node VAM node containing the GPU virtual address used for binding
 *
 * This function unbinds a buffer from the PPGTT by clearing its page table
 * entries. The GPU virtual address mappings are removed. The caller is responsible
 * for freeing the VAM node after this call. After unbinding, the GPU cannot access
 * the buffer through this PPGTT.
 */
void ppgtt_unbind(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node)
{
	u64 addr = ppgtt_vam_node->addr;
	oal_mutex_lock(&ppgtt->lock);
	unbind_in_range(ppgtt, addr, bo->size);
	oal_atomic_set(&ppgtt->tlb_invalidation, 1);
	oal_mutex_unlock(&ppgtt->lock);
}

/**
 * @brief Initialize a Per-Process Graphics Translation Table (PPGTT)
 * @param dev Pointer to the IEGD device structure
 * @param ppgtt Pointer to the PPGTT structure to initialize
 * @return true on success, false on failure
 *
 * This function initializes a PPGTT with a 256TB (48-bit) virtual address space.
 * It sets up the VAM (Virtual Address Manager) for address allocation and
 * The PPGTT provides per-process GPU memory isolation.
 */
bool ppgtt_init(struct iegd_device *dev, struct iegd_ppgtt *ppgtt)
{
	DBG("iegd ppgtt_init: Initializing PPGTT\n");
	OAL_BUG_ON(!dev || !ppgtt);
	ppgtt->size = 1ULL << 48; /* 256TB PPGTT size */

	vam_init(&ppgtt->vam, 0, ppgtt->size);
	ppgtt->dev = dev;
	ppgtt->dma_dev = oal_pci_dev_to_device(dev->pdev);

	if (!pt_root_init(ppgtt)) {
		DBG("iegd ppgtt_init: page table root initialization failed\n");
		vam_fini(&ppgtt->vam);
		return false;
	}

	oal_mutex_init(&ppgtt->lock);
	oal_atomic_set(&ppgtt->tlb_invalidation, 0);
	return true;
}

/**
 * @brief Clean up and destroy a PPGTT
 * @param ppgtt Pointer to the PPGTT structure to clean up
 *
 * This function tears down a PPGTT by destroying the page tables and VAM.
 */
void ppgtt_fini(struct iegd_ppgtt *ppgtt)
{
	DBG("iegd ppgtt_fini: Exiting PPGTT\n");
	OAL_BUG_ON(!ppgtt);

	pt_root_fini(ppgtt);
	vam_fini(&ppgtt->vam);
}

/**
 * @brief Get the PPGTT root descriptor for context image programming
 * @param ppgtt Pointer to the PPGTT structure
 * @return Encoded descriptor (root DMA address | PRESENT | RW | PAT_UC)
 *
 * Returns the root page DMA address encoded via encode_pte() for writing
 * into the Xe2 context image PTBP (Page Table Base Pointer) registers
 * (CTX_PDP0_UDW:CTX_PDP0_LDW). The encoding uses pat_index=3
 * (XE_CACHE_NONE / UC on Xe2) so the hardware page-table walker reads
 * the root page directly from DRAM without caching, matching the WC
 * write path used by root_page_init(). Hardware checks the PRESENT bit
 * (bit 0) to validate the pointer.
 */
u64 ppgtt_get_descriptor(struct iegd_ppgtt *ppgtt)
{
	return encode_pte(ppgtt->pt_root.root_dma_addr, true, ppgtt->dev->platform);
}

/**
 * @brief Check and clear the PPGTT TLB invalidation pending flag
 * @param ppgtt Pointer to the PPGTT structure
 * @return true if TLB invalidation is needed, false otherwise
 *
 * Atomically reads and clears the pending flag set by ppgtt_bind/ppgtt_unbind.
 * Call before GPU submission to determine whether a TLB invalidation is needed.
 * If true, send an XE_GUC_ACTION_TLB_INVALIDATION H2G message to GuC and
 * fence subsequent submissions on its completion.
 */
bool ppgtt_need_tlb_invalidation(struct iegd_ppgtt *ppgtt) { return oal_atomic_xchg(&ppgtt->tlb_invalidation, 0) != 0; }
