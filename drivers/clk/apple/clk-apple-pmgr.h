/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _CLK_APPLE_PMGR_H
#define _CLK_APPLE_PMGR_H

#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/sizes.h>
#include <linux/types.h>

#define APPLE_PMGR_ADT_MAX_SIZE		SZ_16M
#define APPLE_PMGR_ADT_HDR_SIZE		8U
#define APPLE_PMGR_ADT_PROP_NAME_SIZE	32U
#define APPLE_PMGR_ADT_PROP_HDR_SIZE	36U
#define APPLE_PMGR_ADT_MAX_PROPS	4096U
#define APPLE_PMGR_ADT_MAX_CHILDREN	4096U
#define APPLE_PMGR_ADT_MAX_DEPTH	32U
#define APPLE_PMGR_ADT_ALIGN		4U
#define APPLE_PMGR_ADT_PROP_SIZE_MASK	GENMASK(30, 0)

#define APPLE_PMGR_CLK_DIE_MASK		GENMASK(31, 28)
#define APPLE_PMGR_CLK_ID_MASK		GENMASK(27, 0)
#define APPLE_PMGR_CLK_REF_ID		4U
#define APPLE_PMGR_CLK_REF_RATE		24000000UL
#define APPLE_PMGR_CLK_TABLE_BASE	256U
#define APPLE_PMGR_CLK_MAX_TABLE	1024U
#define APPLE_PMGR_CLK_MAX_DIES		16U
#define APPLE_PMGR_CLK_MAX_APERTURES	128U
#define APPLE_PMGR_CLK_MAX_NCO_WINS	16U
#define APPLE_PMGR_CLK_HINT_LEN		24U
#define APPLE_PMGR_CLK_DEFAULT_STRIDE	0x2000000000ULL

#define APPLE_PMGR_CLK_REG_ADDR_MASK	GENMASK_ULL(55, 0)
#define APPLE_PMGR_CLK_PLL_MAX_INDEX	0x1000ULL

#define APPLE_PMGR_CLKCFG_ENABLE	BIT(31)
#define APPLE_PMGR_CLKCFG_BUSY		BIT(30)
#define APPLE_PMGR_CLKCFG_SRC_SEL	GENMASK(27, 24)

#define APPLE_PMGR_NCO_STRIDE		0x4000U
#define APPLE_PMGR_NCO_REGSIZE		20U
#define APPLE_PMGR_NCO_REG_CTRL		0x00U
#define APPLE_PMGR_NCO_CTRL_ENABLE	BIT(31)
#define APPLE_PMGR_NCO_REG_DIV		0x04U
#define APPLE_PMGR_NCO_DIV_FINE		GENMASK(1, 0)
#define APPLE_PMGR_NCO_DIV_COARSE	GENMASK(12, 2)
#define APPLE_PMGR_NCO_REG_INC1		0x08U
#define APPLE_PMGR_NCO_REG_INC2		0x0cU

#define APPLE_PMGR_NCO_LFSR_POLY	0xa01U
#define APPLE_PMGR_NCO_LFSR_INIT	0x7ffU
#define APPLE_PMGR_NCO_LFSR_LEN		11U
#define APPLE_PMGR_NCO_LFSR_PERIOD	(BIT(APPLE_PMGR_NCO_LFSR_LEN) - 1U)
#define APPLE_PMGR_NCO_LFSR_TBLSIZE	BIT(APPLE_PMGR_NCO_LFSR_LEN)
#define APPLE_PMGR_NCO_COARSE_OFF	2U

enum apple_pmgr_clk_kind {
	APPLE_PMGR_CLK_FIXED = 0,
	APPLE_PMGR_CLK_PLL,
	APPLE_PMGR_CLK_CLKCFG,
	APPLE_PMGR_CLK_NCO,
	APPLE_PMGR_CLK_ADT_ONLY,
};

struct apple_pmgr_clk_aperture {
	u64 start;
	u64 size;
};

struct apple_pmgr_clk_adt {
	u32 die_count;
	u64 die_stride;
	unsigned int num_clks;
	u32 *freqs;
	u64 *regs;
	u32 *nclk;
	char (*hints)[APPLE_PMGR_CLK_HINT_LEN];
	unsigned int num_apertures;
	struct apple_pmgr_clk_aperture apertures[APPLE_PMGR_CLK_MAX_APERTURES];
};

struct apple_pmgr_clk_nco_tbl {
	u16 inv[APPLE_PMGR_NCO_LFSR_TBLSIZE];
};

struct apple_pmgr_clk {
	struct clk_hw hw;
	void __iomem *reg;
	const struct apple_pmgr_clk_nco_tbl *nco_tbl;
	u64 reg_phys;
	unsigned long adt_rate;
	u32 selector;
	u32 nclk;
	u8 die;
	enum apple_pmgr_clk_kind kind;
};

struct apple_pmgr_clk_die {
	struct apple_pmgr_clk ref_clk;
	struct apple_pmgr_clk *table_clks;
	u8 die_id;
};

struct apple_pmgr_clk_provider {
	struct device *dev;
	struct apple_pmgr_clk_die *dies;
	struct apple_pmgr_clk_nco_tbl *nco_tbl;
	unsigned int first_die;
	unsigned int num_dies;
	unsigned int num_table_clks;
	bool multi_die_specifier;
};

int apple_pmgr_clk_parse_adt(const void *adt, size_t size,
			     struct apple_pmgr_clk_adt *out);
void apple_pmgr_clk_free_adt(struct apple_pmgr_clk_adt *adt);
int apple_pmgr_clk_resolve_provider_die(const struct apple_pmgr_clk_adt *adt,
					bool has_pmgr_phys, u64 pmgr_phys,
					u32 *out_die);
enum apple_pmgr_clk_kind
apple_pmgr_clk_classify(u32 adt_rate, u64 raw_reg, bool has_reg,
			const struct apple_pmgr_clk_aperture *aps,
			unsigned int num_aps,
			const struct apple_pmgr_clk_aperture *nco_wins,
			unsigned int num_nco, int *out_ap_idx);
void apple_pmgr_clk_nco_init_tbl(struct apple_pmgr_clk_nco_tbl *tbl);
unsigned long apple_pmgr_clk_nco_calc_rate(const struct apple_pmgr_clk_nco_tbl *tbl,
					   unsigned long parent_rate,
					   u32 div_reg, u32 inc1, u32 inc2);
struct clk_hw *apple_pmgr_clk_xlate(struct apple_pmgr_clk_provider *prov,
				    unsigned int args_count, u32 spec);
void apple_pmgr_clk_sanitize_hint(char *dst, size_t dst_size,
				  const char *src, size_t src_len);
int apple_pmgr_clk_clkcfg_is_enabled_raw(void __iomem *reg);
int apple_pmgr_clk_nco_is_enabled_raw(void __iomem *reg);
bool apple_pmgr_clk_calc_map_span(const struct apple_pmgr_clk_aperture *ap,
				  u64 min_addr, u64 max_end,
				  u64 *out_start, u64 *out_end);
const struct clk_ops *apple_pmgr_clk_get_ops(enum apple_pmgr_clk_kind kind,
					     bool has_mmio,
					     unsigned long *out_flags);

#endif /* _CLK_APPLE_PMGR_H */
